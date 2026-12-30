/**
 * @file main.c
 * @brief Pico.Lab Firmware
 * 2026 Maximilian Kern
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <malloc.h>
#include <math.h>

// Board API & USB Stack
#include "bsp/board_api.h"
#include "tusb.h"

// Pico SDK Hardware Drivers
#include "hardware/clocks.h"
#include "hardware/vreg.h"
#include "hardware/flash.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "hardware/adc.h"
#include "hardware/uart.h"
#include "hardware/i2c.h"
#include "hardware/spi.h"
#include "hardware/regs/addressmap.h"
#include "hardware/regs/sysinfo.h"
#include "hardware/watchdog.h"
#include "hardware/dma.h"
#include "hardware/timer.h"
#include "hardware/pio.h"
#include "hardware/pio_instructions.h"
#include "hardware/sync.h"
#include "pico/bootrom.h"
#include "pico/critical_section.h"
#include "pico/unique_id.h"
#include "pico/multicore.h"
#include "pico/flash.h"

// Network Services & lwIP
#include "dhserver.h"
#include "dnserver.h"
#include "httpd.h"
#include "lwip/apps/httpd.h"
#include "lwip/ethip6.h"
#include "lwip/init.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/timeouts.h"

#include "board_config.h"
#include "board_core.h"
#include "debug_probe.h"
#include "agent_http.h"
#include "agent_watch.h"

#if PICOLAB_HAS_NEOPIXEL
#include "pico/status_led.h"
#endif

#ifdef INCLUDE_IPERF
  #include "lwip/apps/lwiperf.h"
#endif

#include "logic_analyzer.pio.h"

// Convenience macro to construct netif IPv4 addresses cleanly
#define INIT_IP4(a, b, c, d) { PP_HTONL(LWIP_MAKEU32(a, b, c, d)) }

#ifndef PICO_DEFAULT_LED_PIN
    #define PICO_DEFAULT_LED_PIN 20
#endif

#define NUM_MANAGED_PINS PICOLAB_NUM_DIGITAL_PINS
#define NUM_ANALOG_CHANNELS PICOLAB_NUM_ANALOG_CHANNELS
#define MANAGED_PINS PICOLAB_MANAGED_PINS

// Connection state blinking frequencies (ms)
enum {
    BLINK_NOT_MOUNTED = 250,
    BLINK_MOUNTED = 1000,
    BLINK_SUSPENDED = 2500,
};

static uint32_t blink_interval_ms = BLINK_NOT_MOUNTED;

// Longest time each core 0 task held up the main loop. A long stall delays USB handling.
enum { STAGE_USB, STAGE_PROBE, STAGE_LWIP, STAGE_CLI, STAGE_LED, STAGE_SSE,
       STAGE_UART, STAGE_BUTTON, STAGE_NETTX, STAGE_AGENT, STAGE_COUNT };
static const char *const stage_names[STAGE_COUNT] = {
    "usb", "probe", "lwip", "cli", "led", "sse", "uart", "button", "net-tx", "agent"
};
static volatile uint32_t stage_max_us[STAGE_COUNT];
static uint32_t loop_stage_us;
static uint32_t loop_stage_percent;
extern volatile uint32_t rp2040_usb_stale_recoveries;
#define RUN_STAGE(stage, call) do { \
    uint32_t stage_start = time_us_32(); \
    call; \
    uint32_t stage_dt = time_us_32() - stage_start; \
    loop_stage_us += stage_dt; \
    if (stage_dt > stage_max_us[stage]) stage_max_us[stage] = stage_dt; \
} while (0)
static struct netif netif_data;

// Transmit buffer queue for offloading network frames to TinyUSB
#define TX_PBUF_QUEUE_LEN 64
static struct pbuf* tx_pbuf_queue[TX_PBUF_QUEUE_LEN];
static int tx_pbuf_head = 0;
static int tx_pbuf_tail = 0;

// Static IP and DHCP lease allocations for RNDIS/ECM USB ethernet link
uint8_t tud_network_mac_address[6] = {0x02, 0x02, 0x84, 0x6A, 0x96, 0x00};
static const ip4_addr_t ipaddr  = INIT_IP4(192, 168, 7, 1);
static const ip4_addr_t netmask = INIT_IP4(255, 255, 255, 0);
static const ip4_addr_t gateway = INIT_IP4(0, 0, 0, 0);

// Pool of IP addresses the server is allowed to hand out
static dhcp_entry_t entries[] = {
    {{0}, INIT_IP4(192, 168, 7, 2), 24 * 60 * 60},
    {{0}, INIT_IP4(192, 168, 7, 3), 24 * 60 * 60},
    {{0}, INIT_IP4(192, 168, 7, 4), 24 * 60 * 60},
};

// Configuration for the USB network DHCP server
static const dhcp_config_t dhcp_config = {
    .router = INIT_IP4(0, 0, 0, 0),     // No default gateway (local network only)
    .port = 67,                         // Standard DHCP server port
    .dns = INIT_IP4(192, 168, 7, 1),    // Local DNS server IP
    "usb",                              // Network interface name
    TU_ARRAY_SIZE(entries),             // Number of available IP addresses to hand out
    entries                             // Array containing the actual IP addresses
};

// Global system information variables for keeping track of Flash, RAM and stuff.
char global_serial_str[17] = {0};
uint32_t global_flash_mb = 0;
extern char __flash_binary_start;       // The start address of the program in flash memory
extern char __flash_binary_end;         // The end address of the program in flash memory
extern char __StackTop;                 // The top of the SRAM (used to calculate total RAM)
extern char __bss_end__;                // The end of static variables (used to calculate used RAM)
extern char __end__;
extern char __HeapLimit;

// Calculates total hardware RAM based on linker stack boundaries
uint32_t get_total_ram(void) {
    return (uint32_t)&__StackTop - SRAM_BASE;
}

// Calculates statically allocated RAM (BSS/DATA) + any dynamic heap
uint32_t get_used_ram(void) {
    uint32_t static_ram = (uint32_t)&__bss_end__ - SRAM_BASE;
    struct mallinfo m = mallinfo();
    return static_ram + m.uordblks;
}

static uint32_t get_free_heap_estimate(void) {
    uint32_t capacity = (uint32_t)(&__HeapLimit - &__end__);
    struct mallinfo m = mallinfo();
    uint32_t used = (uint32_t)(m.arena - m.fordblks);
    return used < capacity ? capacity - used : 0;
}

// Set when the previous run ended because the watchdog expired
static bool last_reset_by_watchdog = false;

// Deferred system reboot flags handled during main core loop
volatile bool reboot_to_bootsel_pending = false;
volatile bool send_sysinfo_pending = false;
volatile bool reboot_normal_pending = false;

// UART Rx and Tx ring buffers for serial bridging over HTTP/SSE
#define UART_RX_BUF_SIZE 256
static char uart_rx_buffer[UART_RX_BUF_SIZE];
static int uart_rx_len = 0;
static bool has_new_uart_data = false;
static uint32_t uart_rx_last_us = 0;

// The RX interrupt keeps bytes safe while core 0 is busy (e.g. SWD debug transfers).
#define UART_RX_RING_SIZE 2048
static volatile uint8_t uart_rx_ring[UART_RX_RING_SIZE];
static volatile uint16_t uart_rx_ring_head = 0;
static volatile uint16_t uart_rx_ring_tail = 0;
static volatile uint32_t uart_rx_ring_overruns = 0;
// Second copy for the agent API, which must not depend on a browser reading the first one
static volatile uint8_t agent_uart_ring[AGENT_UART_RING_SIZE];
static volatile uint32_t agent_uart_received = 0;

#define UART_TX_BUF_SIZE 2048
static uint8_t uart_tx_buffer[UART_TX_BUF_SIZE];
static uint16_t uart_tx_head = 0;
static uint16_t uart_tx_tail = 0;

#define CLI_RX_BUF_SIZE 256
static char cli_rx_buffer[CLI_RX_BUF_SIZE];
static int cli_rx_len = 0;

// Forward Declarations for CLI Tasks
static void cli_write_all(const char *data, size_t len);
static void watchdog_service(void);
static bool parse_uint_auto(const char *text, unsigned int *value);

// Server-Sent Events (SSE) state
#define SSE_MAX_CLIENTS 4
#define SSE_MAX_REQUEST 1023
typedef struct {
    struct tcp_pcb *pcb;
    char request[SSE_MAX_REQUEST + 1];
    uint16_t request_length;
    bool requested;
    bool headers_sent;
    bool logic_receiving;
    bool blocked;
    uint32_t connected_since;
    uint32_t blocked_since;
    size_t blocked_length;
} sse_client_t;
static sse_client_t sse_clients[SSE_MAX_CLIENTS];
static volatile bool browser_connection_active = false; // True if a client dashboard is currently connected
// Tracks the active HTTP POST connection (used for UART TX routing)
static void *current_post_connection = NULL;
static int uart_post_remaining;
static bool uart_post_failed;
// Bus results must not overwrite each other when multiple pages issue commands.
#define BUS_EVENT_QUEUE_SIZE 8
static char bus_event_payload[BUS_EVENT_QUEUE_SIZE][640];
static unsigned int bus_event_head;
static unsigned int bus_event_tail;
static unsigned int bus_event_count;
static unsigned int bus_request_id = 0;

// Formats a JSON string for I2C/SPI bus events and flags it for transmission.
static void queue_bus_event_json(const char *format, ...) {
    char *payload = bus_event_payload[bus_event_head];
    const size_t capacity = sizeof(bus_event_payload[0]);
    va_list args;
    va_start(args, format);
    vsnprintf(payload, capacity, format, args);
    va_end(args);
    if (bus_request_id != 0) {
        size_t len = strlen(payload);
        if (len > 0 && payload[len - 1] == '}') {
            snprintf(payload + len - 1, capacity - len + 1,
                     ",\"id\":%u}", bus_request_id);
        }
    }
    bus_event_head = (bus_event_head + 1) % BUS_EVENT_QUEUE_SIZE;
    bus_event_count++;
}

// Inter-core shared data buffers (Core 1 updates, Core 0 streams to client)
volatile uint16_t shared_analog[4] = {0, 0, 0, 0};
volatile uint16_t shared_digital = 0;
// 'real' stores actual ADC hardware readings; 'mock' pushes 0 to the client when rails are disabled
volatile uint16_t shared_psu_real[4] = {0, 0, 0, 0};
volatile uint16_t shared_psu_mock[4] = {0, 0, 0, 0};
static volatile bool psu_5v_enabled = PICOLAB_HAS_ADJ_RAIL ? true : false;
static volatile bool psu_3v3_enabled = PICOLAB_HAS_ADJ_RAIL ? true : false;
static volatile bool psu_adj_enabled = PICOLAB_HAS_ADJ_RAIL ? true : false;
static volatile bool psu_adj_state_known = false;
static volatile bool psu_adj_voltage_known = false;
static volatile bool psu_adj_current_known = false;
static volatile uint16_t psu_adj_voltage_mv = 1100;
static volatile uint16_t psu_adj_current_ma = 500;
static uint32_t uart_baud_hz = PICOLAB_UART_BAUD_RATE;
static uint32_t i2c0_baud_hz = 100000;
static uint32_t spi0_baud_hz = 1000000;
static bool i2c0_configured = false;
static bool spi0_configured = false;

#if PICOLAB_HAS_ADJ_RAIL
static bool rail_i2c_configured = false;
#endif

#define I2C_SCAN_TIMEOUT_US 2000
#define I2C_XFER_TIMEOUT_US 5000


// Driver Output Strength Configuration
static bool set_gpio_drive_strength(uint8_t phys_pin, int drive_ma) {
    switch (drive_ma) {
        case 2:  gpio_set_drive_strength(phys_pin, GPIO_DRIVE_STRENGTH_2MA);  return true;
        case 4:  gpio_set_drive_strength(phys_pin, GPIO_DRIVE_STRENGTH_4MA);  return true;
        case 8:  gpio_set_drive_strength(phys_pin, GPIO_DRIVE_STRENGTH_8MA);  return true;
        case 12: gpio_set_drive_strength(phys_pin, GPIO_DRIVE_STRENGTH_12MA); return true;
        default: return false;
    }
}

// Reads JEDEC ID directly via SPI flash commands to determine total onboard storage size.
static void detect_flash_size(void) {
    // 0x9F is the standard JEDEC command for Read Identification
    uint8_t txbuf[4] = {0x9F, 0, 0, 0};
    uint8_t rxbuf[4] = {0};
    // Disable interrupts to prevent XIP (Execute-In-Place) collisions.
    uint32_t saved_irq = save_and_disable_interrupts();
    flash_do_cmd(txbuf, rxbuf, 4);
    restore_interrupts(saved_irq);
    // rxbuf[3] contains the capacity ID (e.g., 0x15 = 2MB, 0x16 = 4MB)
    if (rxbuf[3] >= 0x10 && rxbuf[3] <= 0x20) {
        global_flash_mb = (1 << rxbuf[3]) / (1024 * 1024);
    } else {
        global_flash_mb = PICO_FLASH_SIZE_BYTES / (1024 * 1024);
    }
}

// Queue system-level commands to ensure the network stack and USB interrupts have time to finish their current tasks
static bool queue_system_command(const char *cmd) {
    if (!cmd) return false;

    if (strcmp(cmd, "bootsel") == 0) {
        reboot_to_bootsel_pending = true;
        return true;
    }
    if (strcmp(cmd, "about") == 0) {
        send_sysinfo_pending = true;
        return true;
    }
    if (strcmp(cmd, "reboot") == 0) {
        reboot_normal_pending = true;
        return true;
    }

    return false;
}

static void spi0_apply_config(uint32_t baud_hz) {
    spi_init(PICOLAB_SPI_ID, baud_hz);
    spi0_baud_hz = baud_hz;
    gpio_set_function(PICOLAB_SPI_SCK_PIN, GPIO_FUNC_SPI);
    gpio_set_function(PICOLAB_SPI_MOSI_PIN, GPIO_FUNC_SPI);
    gpio_set_function(PICOLAB_SPI_MISO_PIN, GPIO_FUNC_SPI);
    spi0_configured = true;
}

static void uart_apply_config(uint32_t baud_hz) {
    if (baud_hz == 0) return;
    uart_baud_hz = uart_set_baudrate(PICOLAB_UART_ID, baud_hz);
}

// ADC abstraction layer
static bool is_analog_channel_available(int channel) {
    return channel >= 0 && channel < NUM_ANALOG_CHANNELS && PICOLAB_ADC_INPUTS[channel] != PICOLAB_UNUSED_ADC;
}

static uint8_t logical_adc_to_hw_input(int channel) {
    if (!is_analog_channel_available(channel)) return 0;
    return PICOLAB_ADC_INPUTS[channel];
}

// Converts a bitmask of logical board channels into a bitmask of hardware ADC channels (used for DMA)
static uint32_t logical_adc_mask_to_hw_mask(uint8_t logical_mask) {
    uint32_t hw_mask = 0;
    for (int i = 0; i < NUM_ANALOG_CHANNELS; i++) {
        if ((logical_mask & (1u << i)) && is_analog_channel_available(i)) {
            hw_mask |= (1u << logical_adc_to_hw_input(i));
        }
    }
    return hw_mask;
}

static float analog_raw_to_volts(uint16_t raw) {
    return ((float)raw / 4095.0f) * PICOLAB_ADC_FULL_SCALE_V;
}

// GPIO Read helper abstraction. Handles RP2350 high GPIO pin registers (>32) correctly.
static inline bool safe_gpio_get(uint gpio) {
#if defined(PICO_RP2350)
    if (gpio >= 32) {
        return !!(sio_hw->gpio_hi_in & (1u << (gpio - 32)));
    }
#endif
    return !!(sio_hw->gpio_in & (1u << gpio));
}

// Sets the direction (input/output) of a managed GPIO pin. Handles level shifters or bare GPIO.
static void board_set_pin_direction(int pin_index, bool output_enabled) {
    if (pin_index < 0 || pin_index >= NUM_MANAGED_PINS) return;

    uint8_t phys_pin = MANAGED_PINS[pin_index];
    if (!output_enabled) {
        gpio_set_dir(phys_pin, GPIO_IN);
        // A pin in PWM mode ignores the SIO direction and would keep driving the level shifter
        if (gpio_get_function(phys_pin) != GPIO_FUNC_SIO) gpio_set_function(phys_pin, GPIO_FUNC_SIO);
    }

    // The GPIO only drives while the level shifter points outwards, so they never fight each other
#if PICOLAB_HAS_EXT_DIR_CTRL
    uint8_t ctrl_pin = PICOLAB_DIR_CTRL_PINS[pin_index];
    if (ctrl_pin != PICOLAB_UNUSED_PIN) {
        gpio_put(ctrl_pin, output_enabled ? PICOLAB_DIR_OUT_LEVEL : !PICOLAB_DIR_OUT_LEVEL);
    }
#endif

    if (output_enabled) gpio_set_dir(phys_pin, GPIO_OUT);
}

// Drives a managed pin to a fixed level, taking it over from PWM if needed.
static void board_write_pin(int pin_index, bool level) {
    if (pin_index < 0 || pin_index >= NUM_MANAGED_PINS) return;

    uint8_t phys_pin = MANAGED_PINS[pin_index];
    agent_pin_changed(pin_index);
    gpio_put(phys_pin, level);
    board_set_pin_direction(pin_index, true);
    gpio_set_function(phys_pin, GPIO_FUNC_SIO);
}

static void board_set_pin_pull(int pin_index, bool pull_up) {
    if (pin_index < 0 || pin_index >= NUM_MANAGED_PINS) return;

    uint8_t phys_pin = MANAGED_PINS[pin_index];

#if PICOLAB_HAS_EXT_PULLUP_CTRL
    uint8_t ctrl_pin = PICOLAB_PULLUP_CTRL_PINS[pin_index];
    if (ctrl_pin != PICOLAB_UNUSED_PIN) {
        gpio_put(ctrl_pin, pull_up ? PICOLAB_PULLUP_ENABLE_LEVEL : !PICOLAB_PULLUP_ENABLE_LEVEL);
    }
    gpio_set_pulls(phys_pin, false, false);
#else
    gpio_set_pulls(phys_pin, pull_up, false);
#endif
}

// Captures the digital state of all managed pins simultaneously.
static uint8_t read_logic_bus_state(void) {
    uint8_t value = 0;
    for (int i = 0; i < NUM_MANAGED_PINS; i++) {
        if (safe_gpio_get(MANAGED_PINS[i])) value |= (1u << i);
    }
    return value;
}

#if PICOLAB_HAS_ADJ_RAIL
// MP28167 I2C PMIC Register Map
#define MP28167_REG_VREF_L 0x00u
#define MP28167_REG_VREF_H 0x01u
#define MP28167_REG_VREF_GO 0x02u
#define MP28167_REG_IOUT_LIM 0x03u
#define MP28167_REG_CTL1 0x04u

#define MP28167_CTL1_EN_BIT 0x80u
#define MP28167_CTL1_DEFAULT 0xF0u

#define MP28167_VREF_MIN_MV 80.0f
#define MP28167_VREF_MAX_MV 1637.0f
#define MP28167_VREF_LSB_MV 0.8f

#define MP28167_IOUT_MIN_MA 0u
#define MP28167_IOUT_MAX_MA 6350u
#define MP28167_IOUT_STEP_MA 50u

// Cache for CTL1 register to avoid unnecessary read-modify-write cycles
static uint8_t rail_ctl1_shadow = MP28167_CTL1_DEFAULT;

static void rail_i2c_apply_config(void) {
    i2c_deinit(PICOLAB_RAIL_I2C_ID);
    i2c_init(PICOLAB_RAIL_I2C_ID, PICOLAB_RAIL_I2C_BAUD_HZ);
    gpio_set_function(PICOLAB_RAIL_I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(PICOLAB_RAIL_I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(PICOLAB_RAIL_I2C_SDA_PIN);
    gpio_pull_up(PICOLAB_RAIL_I2C_SCL_PIN);
    rail_i2c_configured = true;
}

static bool rail_write_u8(uint8_t reg, uint8_t value) {
    if (!rail_i2c_configured) rail_i2c_apply_config();

    uint8_t payload[2] = {reg, value};
    int ret = i2c_write_timeout_us(PICOLAB_RAIL_I2C_ID, PICOLAB_RAIL_I2C_ADDR, payload, 2, false, I2C_XFER_TIMEOUT_US);
    return ret == (int)sizeof(payload);
}

static bool rail_write_bytes(const uint8_t *payload, size_t length) {
    if (!rail_i2c_configured) rail_i2c_apply_config();

    int ret = i2c_write_timeout_us(PICOLAB_RAIL_I2C_ID, PICOLAB_RAIL_I2C_ADDR, payload, length, false, I2C_XFER_TIMEOUT_US);
    return ret == (int)length;
}

static bool rail_hw_set_voltage_mv(uint16_t millivolts) {
    // Clamp requested voltage to safe hardware limits
    if (millivolts < PICOLAB_RAIL_VOUT_MIN_MV) millivolts = PICOLAB_RAIL_VOUT_MIN_MV;
    if (millivolts > PICOLAB_RAIL_VOUT_MAX_MV) millivolts = PICOLAB_RAIL_VOUT_MAX_MV;

    // Compensate for hardware feedback divider network
    float vref_mv = ((float)millivolts) / PICOLAB_RAIL_FB_GAIN;
    if (vref_mv < MP28167_VREF_MIN_MV) vref_mv = MP28167_VREF_MIN_MV;
    if (vref_mv > MP28167_VREF_MAX_MV) vref_mv = MP28167_VREF_MAX_MV;

    // Convert target VREF to 11-bit DAC code
    uint16_t vref_code = (uint16_t)((vref_mv / MP28167_VREF_LSB_MV) + 0.5f);
    if (vref_code > 2047u) vref_code = 2047u;

    uint8_t tx[4] = {
        MP28167_REG_VREF_L,
        (uint8_t)(vref_code & 0x07u),
        (uint8_t)((vref_code >> 3) & 0xFFu),
        0x01u // GO bit to apply new voltage
    };
    return rail_write_bytes(tx, sizeof(tx));
}

static bool rail_hw_set_current_ma(uint16_t milliamps) {
    if (milliamps < MP28167_IOUT_MIN_MA) milliamps = MP28167_IOUT_MIN_MA;
    if (milliamps > MP28167_IOUT_MAX_MA) milliamps = MP28167_IOUT_MAX_MA;
    
    // Calculate 7-bit current limit code (50mA per step)
    uint16_t code = (uint16_t)(milliamps / MP28167_IOUT_STEP_MA);
    if (code > 127u) code = 127u;
    return rail_write_u8(MP28167_REG_IOUT_LIM, (uint8_t)code);
}

/**
 * Brings up adjustable power regulator safely. Interrupts disabled temporarily during
 * reset to hit the tight initial I2C response window of the regulator PMIC.
 */
static bool rail_safe_startup(void) {
    uint en = PICOLAB_RAIL_EN_PIN;
    
    // Hard-reset the PMIC by pulling enable pin low
    gpio_init(en);
    gpio_set_dir(en, GPIO_OUT);
    gpio_put(en, 0); 

    rail_i2c_apply_config();

    // Disable output in software before releasing hardware reset
    rail_ctl1_shadow &= (uint8_t)~MP28167_CTL1_EN_BIT;
    uint8_t ctl1_tx[2] = { MP28167_REG_CTL1, rail_ctl1_shadow };

    uint32_t irqs = save_and_disable_interrupts(); 
    gpio_put(en, 1);

    // Spam I2C bus to catch the PMIC exactly when it wakes up
    uint32_t start_time = time_us_32(); 
    bool disabled = false;
    while ((time_us_32() - start_time) < 5000) {
        if (i2c_write_timeout_us(PICOLAB_RAIL_I2C_ID, PICOLAB_RAIL_I2C_ADDR, ctl1_tx, 2, false, 500) == 2) {
            disabled = true;
            break; 
        }
        busy_wait_us_32(10);
    }
    restore_interrupts(irqs); 
    
    return disabled && rail_hw_set_voltage_mv(psu_adj_voltage_mv);
}

static bool rail_hw_enable(bool enabled) {
    if (enabled) {
        // Temporarily raise current limit to handle startup inrush
        if (!rail_hw_set_current_ma(2000)) return false;
        if (!rail_hw_set_voltage_mv(psu_adj_voltage_mv)) {
            (void)rail_hw_set_current_ma(psu_adj_current_ma);
            return false;
        }
        
        /* Internal DAC tracking stabilization delay to prevent startup voltage overshoot */
        busy_wait_us_32(10000); 
        
        uint8_t enabled_ctl = rail_ctl1_shadow | MP28167_CTL1_EN_BIT;
        if (!rail_write_u8(MP28167_REG_CTL1, enabled_ctl)) {
            (void)rail_hw_set_current_ma(psu_adj_current_ma);
            return false;
        }
        rail_ctl1_shadow = enabled_ctl;
        
        // Wait for voltage to settle before applying user current limit
        busy_wait_us_32(2000);
        if (!rail_hw_set_current_ma(psu_adj_current_ma)) {
            uint8_t disabled_ctl = rail_ctl1_shadow & (uint8_t)~MP28167_CTL1_EN_BIT;
            if (rail_write_u8(MP28167_REG_CTL1, disabled_ctl)) rail_ctl1_shadow = disabled_ctl;
            return false;
        }
    } else {
        uint8_t disabled_ctl = rail_ctl1_shadow & (uint8_t)~MP28167_CTL1_EN_BIT;
        if (!rail_write_u8(MP28167_REG_CTL1, disabled_ctl)) return false;
        rail_ctl1_shadow = disabled_ctl;
    }
    return true;
}
#else
// Stub functions for variants without the adjustable rail hardware
static bool rail_hw_enable(bool enabled) { (void)enabled; return false; }
static bool rail_hw_set_voltage_mv(uint16_t millivolts) { (void)millivolts; return false; }
static bool rail_hw_set_current_ma(uint16_t milliamps) { (void)milliamps; return false; }
#endif

static void psu_refresh_telemetry(void) {
    if (!PICOLAB_HAS_ADJ_RAIL) {
        shared_psu_mock[0] = 0;
        shared_psu_mock[1] = 0;
        shared_psu_mock[2] = 0;
        shared_psu_mock[3] = 0;
        return;
    }

    // Zero out mock telemetry values if the respective rail is physically disabled
    shared_psu_mock[0] = psu_5v_enabled ? shared_psu_real[0] : 0;
    shared_psu_mock[1] = psu_3v3_enabled ? shared_psu_real[1] : 0;
    shared_psu_mock[2] = (!psu_adj_state_known || psu_adj_enabled) ? shared_psu_real[2] : 0;
    shared_psu_mock[3] = (!psu_adj_state_known || psu_adj_enabled) ? shared_psu_real[3] : 0;
}

static bool parse_on_off_value(const char *text, bool *value) {
    if (!text || !value) return false;
    if (strcmp(text, "1") == 0 || strcmp(text, "on") == 0 || strcmp(text, "true") == 0) {
        *value = true;
        return true;
    }
    if (strcmp(text, "0") == 0 || strcmp(text, "off") == 0 || strcmp(text, "false") == 0) {
        *value = false;
        return true;
    }
    return false;
}

bool psu_set_rail_state(const char *output, bool enabled) {
    if (!PICOLAB_HAS_ADJ_RAIL) return false;
    if (!output) return false;
    if (strcmp(output, "adj") == 0 || strcmp(output, "all") == 0) agent_power_changed();

    // Route enable command to the requested rail
    if (strcmp(output, "5v") == 0) {
        psu_5v_enabled = enabled;
    } else if (strcmp(output, "3v3") == 0) {
        psu_3v3_enabled = enabled;
    } else if (strcmp(output, "adj") == 0) {
        if (!rail_hw_enable(enabled)) {
            psu_adj_state_known = false;
            if (enabled) psu_adj_voltage_known = psu_adj_current_known = false;
            send_sysinfo_pending = true;
            psu_refresh_telemetry();
            return false;
        }
        psu_adj_enabled = enabled;
        psu_adj_state_known = true;
        if (enabled) psu_adj_voltage_known = psu_adj_current_known = true;
    } else if (strcmp(output, "all") == 0) {
        if (!rail_hw_enable(enabled)) {
            psu_adj_state_known = false;
            if (enabled) psu_adj_voltage_known = psu_adj_current_known = false;
            send_sysinfo_pending = true;
            psu_refresh_telemetry();
            return false;
        }
        psu_5v_enabled = enabled;
        psu_3v3_enabled = enabled;
        psu_adj_enabled = enabled;
        psu_adj_state_known = true;
        if (enabled) psu_adj_voltage_known = psu_adj_current_known = true;
    } else {
        return false;
    }

    psu_refresh_telemetry();
    send_sysinfo_pending = true;
    return true;
}

// Settings out of range are refused. Applying the nearest one instead could damage a circuit.
bool psu_adj_voltage_valid(float volts) {
    float millivolts = volts * 1000.0f + 0.5f;
    return isfinite(volts) && millivolts >= PICOLAB_RAIL_VOUT_MIN_MV && millivolts < PICOLAB_RAIL_VOUT_MAX_MV + 1u;
}

// The regulator sets the current limit in 50 mA steps
bool psu_adj_current_valid(unsigned int milliamps) {
    return milliamps >= 50 && milliamps <= 5000 && milliamps % 50 == 0;
}

bool psu_set_adj_voltage(float volts) {
    if (!PICOLAB_HAS_ADJ_RAIL || !psu_adj_voltage_valid(volts)) return false;

    agent_power_changed();
    uint16_t millivolts = (uint16_t)(volts * 1000.0f + 0.5f);
    if (!rail_hw_set_voltage_mv(millivolts)) {
        psu_adj_state_known = false;
        psu_adj_voltage_known = false;
        send_sysinfo_pending = true;
        psu_refresh_telemetry();
        return false;
    }
    psu_adj_voltage_mv = millivolts;
    psu_adj_voltage_known = true;
    psu_refresh_telemetry();
    send_sysinfo_pending = true;
    return true;
}

bool psu_set_adj_current(unsigned int milliamps) {
    if (!PICOLAB_HAS_ADJ_RAIL || !psu_adj_current_valid(milliamps)) return false;

    agent_power_changed();
    if (!rail_hw_set_current_ma((uint16_t)milliamps)) {
        psu_adj_state_known = false;
        psu_adj_current_known = false;
        send_sysinfo_pending = true;
        psu_refresh_telemetry();
        return false;
    }
    psu_adj_current_ma = (uint16_t)milliamps;
    psu_adj_current_known = true;
    psu_refresh_telemetry();
    send_sysinfo_pending = true;
    return true;
}

// Oscilloscope buffer definitions
#define MAX_SCOPE_SAMPLES 4000
#define CAPTURE_BUF_SIZE 12000

// Internal buffers and DMA/Trigger state trackers
static uint16_t raw_buffer[CAPTURE_BUF_SIZE];
volatile uint16_t scope_buffer[MAX_SCOPE_SAMPLES];
volatile bool scope_running = false;
volatile bool scope_triggered = false;
volatile bool scope_data_ready = false;

volatile bool scope_rearm_requested = false;
volatile bool scope_stop_requested = false;

volatile int scope_trig_ch = 0;           
volatile float scope_trig_level_v = 1.5f;
volatile bool scope_trig_rising = true;
volatile float scope_timebase_ms = 10.0f;
volatile float scope_x_offset_ms = 0.0f;
static int scope_dma_chan = -1;
volatile uint8_t scope_active_mask = (1u << PICOLAB_ADC_ACTIVE_CHANNELS) - 1u;
volatile uint8_t scope_active_count = PICOLAB_ADC_ACTIVE_CHANNELS;
volatile int scope_current_samples = MAX_SCOPE_SAMPLES;
volatile int scope_mode = 0; // 0 = Normal, 1 = Single, 2 = Auto

static uint32_t hunt_index = 0;
static uint32_t trigger_index = 0;
static uint32_t stop_index = 0;
static bool trigger_armed = false;
static uint32_t auto_hunt_start_ms = 0;

// Counts core 1 loops so that core 0 can tell when acquisition has stopped responding
static volatile uint32_t core1_heartbeat = 0;
static volatile uint32_t core1_reading_count = 0;

// Logic analyzer buffer definitions
#if defined(PICO_RP2040) // The RP2040 does not have enough SRAM for the full array
    #define MAX_LOGIC_SAMPLES 20000
#else
    #define MAX_LOGIC_SAMPLES 80000
#endif
volatile uint8_t logic_buffer[MAX_LOGIC_SAMPLES];
volatile bool logic_running = false;
volatile bool logic_triggered = false;
volatile bool logic_data_ready = false;
volatile bool logic_rearm_requested = false;
volatile uint32_t logic_generation = 0;
volatile int logic_trig_pin = 0; 
volatile bool logic_trig_rising = true;
volatile float logic_sample_rate_hz = 10000000.0f;
static int logic_dma_chan = -1;
static uint logic_sm = 0;
static uint logic_pio_offset = 0;
static int logic_send_state = 0; // 0 = idle, 1 = sending data, 2 = sending the end event
// Keeps a finished capture on core 1 from racing with a new run/stop command on core 0
static critical_section_t logic_lock;

#if PICOLAB_HAS_NEOPIXEL
static void status_led_show_connection_state(void) {
    uint32_t color;
    if (reboot_to_bootsel_pending) {
        color = PICO_COLORED_STATUS_LED_COLOR_FROM_RGB(0x00, 0x00, 0x12); // Blue for bootloader
    } else if (browser_connection_active) {
        color = PICO_COLORED_STATUS_LED_COLOR_FROM_RGB(0x00, 0x12, 0x00); // Green for active connection
    } else {
        color = PICO_COLORED_STATUS_LED_COLOR_FROM_RGB(0x12, 0x00, 0x00); // Red for disconnected/idle
    }
    (void)colored_status_led_set_on_with_color(color);
}
#else
static void status_led_write(bool on) {
    board_led_write(on);
}

static void status_led_show_connection_state(void) {
    status_led_write(reboot_to_bootsel_pending || browser_connection_active);
}
#endif

static void led_blinking_task(void) {
#if PICOLAB_HAS_NEOPIXEL
    static bool prev_bootsel = false;
    static bool prev_browser = false;
    static bool first_run = true;

    bool current_bootsel = reboot_to_bootsel_pending;
    bool current_browser = browser_connection_active;

    // Only update PIO if the state actually changes
    if (first_run || (current_bootsel != prev_bootsel) || (current_browser != prev_browser)) {
        status_led_show_connection_state();
        prev_bootsel = current_bootsel;
        prev_browser = current_browser;
        first_run = false;
    }
#else
    static uint32_t start_ms = 0;
    static bool led_state = false;
    
    if (to_ms_since_boot(get_absolute_time()) - start_ms < blink_interval_ms) return;
    
    start_ms += blink_interval_ms;
    status_led_write(led_state);
    led_state = !led_state;
#endif
}

// RFC 4648 Base64 encoding table
static const char b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t base64_encode(const uint8_t *src, size_t len, char *out) {
    size_t i = 0, j = 0;
    // Process 3-byte blocks into 4-byte Base64 strings
    for (; i + 2 < len; i += 3) {
        out[j++] = b64_table[(src[i] >> 2) & 0x3F];
        out[j++] = b64_table[((src[i] & 0x3) << 4) | ((src[i + 1] & 0xF0) >> 4)];
        out[j++] = b64_table[((src[i + 1] & 0xF) << 2) | ((src[i + 2] & 0xC0) >> 6)];
        out[j++] = b64_table[src[i + 2] & 0x3F];
    }
    // Handle padding for remaining bytes
    if (i < len) {
        out[j++] = b64_table[(src[i] >> 2) & 0x3F];
        if (i == (len - 1)) {
            out[j++] = b64_table[((src[i] & 0x3) << 4)]; 
            out[j++] = '=';
        } else {
            out[j++] = b64_table[((src[i] & 0x3) << 4) | ((src[i + 1] & 0xF0) >> 4)];
            out[j++] = b64_table[((src[i + 1] & 0xF) << 2)];
        }
        out[j++] = '=';
    }
    out[j] = '\0';
    return j;
}

static const char *query_value(int param_count, char *params[], char *values[], const char *key) {
    for (int i = 0; i < param_count; i++) {
        if (strcmp(params[i], key) == 0) return values[i];
    }
    return NULL;
}

static int query_value_int(int param_count, char *params[], char *values[], const char *key, int fallback) {
    const char *val = query_value(param_count, params, values, key);
    return val ? atoi(val) : fallback;
}

static float query_value_float(int param_count, char *params[], char *values[], const char *key, float fallback) {
    const char *val = query_value(param_count, params, values, key);
    if (!val) return fallback;
    char *end = NULL;
    float parsed = strtof(val, &end);
    return (end != val && isfinite(parsed)) ? parsed : fallback;
}

static float clamp_float(float value, float minimum, float maximum) {
    if (value < minimum) return minimum;
    return value > maximum ? maximum : value;
}

static bool is_valid_pin_index(int pin_index) {
    return pin_index >= 0 && pin_index < NUM_MANAGED_PINS;
}

static uint8_t logic_remap_lut[256];

static void init_logic_remap_lut(void) {
#if PICOLAB_HW_TARGET == HW_PICO
    // Pico GPIO mapping is 1:1, no remapping required
#else
    for (int raw = 0; raw < 256; raw++) {
        uint8_t remapped = 0;
        for (int d = 0; d < NUM_MANAGED_PINS; d++) {
            int bit_pos = MANAGED_PINS[d] - PICOLAB_LOGIC_BASE_PIN;
            if (bit_pos >= 0 && bit_pos < 8) {
                if (raw & (1u << bit_pos)) {
                    remapped |= (1u << d);
                }
            }
        }
        logic_remap_lut[raw] = remapped;
    }
#endif
}

// logic analyzer initialization
void logic_hardware_init(void) {
    init_logic_remap_lut();
    logic_pio_offset = pio_add_program(pio1, &logic_analyzer_program);
    logic_sm = pio_claim_unused_sm(pio1, true);
    logic_dma_chan = dma_claim_unused_channel(true);
}

// Run this exactly when the trigger fires
void arm_logic_analyzer_hardware(uint base_pin, float freq_hz) {
    pio_sm_set_enabled(pio1, logic_sm, false);
    pio_sm_clear_fifos(pio1, logic_sm);
    pio_sm_restart(pio1, logic_sm);
    
    pio_sm_config c = logic_analyzer_program_get_default_config(logic_pio_offset);
    sm_config_set_in_pins(&c, base_pin);
    sm_config_set_in_shift(&c, false, true, 8);
    
    float div = (float)clock_get_hz(clk_sys) / freq_hz;
    if (div < 1.0f) div = 1.0f; // Prevent divider from hitting 0
    if (div > 65535.0f) div = 65535.0f;
    sm_config_set_clkdiv(&c, div);
    
    pio_sm_init(pio1, logic_sm, logic_pio_offset, &c);

    dma_channel_config dmac = dma_channel_get_default_config(logic_dma_chan);
    channel_config_set_transfer_data_size(&dmac, DMA_SIZE_8);
    channel_config_set_read_increment(&dmac, false);
    channel_config_set_write_increment(&dmac, true);
    channel_config_set_dreq(&dmac, pio_get_dreq(pio1, logic_sm, false));

    dma_channel_configure(logic_dma_chan, &dmac,
        logic_buffer,             
        &pio1->rxf[logic_sm],     
        MAX_LOGIC_SAMPLES,        
        true                      
    );
}

// Core 1 logic analyzer routine. Waits for edge trigger condition before capturing sample buffer.
void logic_task(void) {
    static bool logic_armed = false;

    if (logic_rearm_requested) {
        logic_rearm_requested = false;
        __dmb(); // Read the new settings only after accepting the request
        if (dma_channel_is_busy(logic_dma_chan)) {
            dma_channel_abort(logic_dma_chan);
        }
        pio_sm_set_enabled(pio1, logic_sm, false);
        pio_sm_clear_fifos(pio1, logic_sm);
        pio_sm_restart(pio1, logic_sm);
        logic_triggered = false;
        logic_armed = false;
    }

    if (!logic_running) {
        if (dma_channel_is_busy(logic_dma_chan)) {
            dma_channel_abort(logic_dma_chan);
            pio_sm_set_enabled(pio1, logic_sm, false);
        }
        logic_triggered = false;
        logic_armed = false;
        return;
    }
    if (logic_data_ready) return;

    uint trig_pin = MANAGED_PINS[logic_trig_pin];

    // 1. Pre-configure hardware math and DMA
    if (!logic_armed) {
        arm_logic_analyzer_hardware(PICOLAB_LOGIC_BASE_PIN, logic_sample_rate_hz);
        logic_armed = true;
    }

    if (!logic_triggered) {
        bool current_state = safe_gpio_get(trig_pin);

        // Require the signal to be in the opposite state before arming the edge wait.
        bool pre_state_met = (logic_trig_rising && !current_state) ||
                             (!logic_trig_rising && current_state);

        if (pre_state_met) {
            pio_sm_set_enabled(pio1, logic_sm, false);
            pio_sm_clear_fifos(pio1, logic_sm);
            pio_sm_restart(pio1, logic_sm);

            pio_sm_exec(pio1, logic_sm, pio_encode_wait_gpio(logic_trig_rising, trig_pin));
            pio_sm_set_enabled(pio1, logic_sm, true);
            logic_triggered = true;
        }
    } 
    else {
        // 3. Poll DMA completion
        if (!dma_channel_is_busy(logic_dma_chan)) {
            pio_sm_set_enabled(pio1, logic_sm, false);

#if PICOLAB_HW_TARGET != HW_PICO
            for (int i = 0; i < MAX_LOGIC_SAMPLES; i++) {
                logic_buffer[i] = logic_remap_lut[logic_buffer[i]];
            }
#endif
            // Drop the capture if it was stopped or restarted in the meantime
            critical_section_enter_blocking(&logic_lock);
            if (logic_running && !logic_rearm_requested) {
                logic_data_ready = true;
                logic_running = false;
            }
            critical_section_exit(&logic_lock);
            logic_triggered = false;
            logic_armed = false;
        }
    }
}

// Oscilloscope sampling task executing on Core 1.
// Evaluates trigger levels against incoming continuous DMA ring-buffer acquisitions.
static void scope_start_capture(void) {
    adc_run(false);
    adc_fifo_drain();
    adc_set_round_robin(0);

    int first_ch = 0;
    for (int channel = 0; channel < NUM_ANALOG_CHANNELS; channel++) {
        if (scope_active_mask & (1u << channel)) {
            first_ch = logical_adc_to_hw_input(channel);
            break;
        }
    }

    adc_select_input(first_ch);
    if (scope_active_count > 1) {
        adc_set_round_robin(logical_adc_mask_to_hw_mask(scope_active_mask));
    }

    dma_channel_set_write_addr(scope_dma_chan, raw_buffer, false);
    dma_channel_set_trans_count(scope_dma_chan, CAPTURE_BUF_SIZE, true);
    adc_run(true);

    hunt_index = 0;
    trigger_armed = false;
    auto_hunt_start_ms = to_ms_since_boot(get_absolute_time());
}

void scope_task(void) {
    if (!scope_running || scope_data_ready) return;

    // Calculate current write head in the cyclic DMA buffer
    uint32_t current_index = CAPTURE_BUF_SIZE - dma_channel_hw_addr(scope_dma_chan)->transfer_count;

    if (!dma_channel_is_busy(scope_dma_chan) && !scope_triggered) {
        if (hunt_index >= current_index) {
            static uint32_t last_capture_ms = 0;
            // Introduce artificial dead-time to avoid overwhelming the web UI
            if (to_ms_since_boot(get_absolute_time()) - last_capture_ms < 30) return; 
            last_capture_ms = to_ms_since_boot(get_absolute_time());

            scope_start_capture();
            return; 
        }
    }

    // Determine target channel position within the interleaved data
    int target_ch_offset = 0;
    int active_idx = 0;
    for(int b=0; b<NUM_ANALOG_CHANNELS; b++) {
        if(scope_active_mask & (1<<b)) {
            if(b == scope_trig_ch) target_ch_offset = active_idx;
            active_idx++;
        }
    }

    if (!scope_triggered) {
        float total_time_ms = scope_timebase_ms * 10.0f;
        float offset_fraction = scope_x_offset_ms / total_time_ms;
        
        // Calculate pre-trigger sample count based on horizontal offset
        int pre_trigger = (int)(scope_current_samples * (0.5f - offset_fraction));
        
        // Constrain pre-trigger to valid buffer boundaries
        if (pre_trigger < scope_active_count) pre_trigger = scope_active_count;
        if (pre_trigger >= scope_current_samples - scope_active_count) {
            pre_trigger = scope_current_samples - scope_active_count;
        }

        // Snap pre-trigger alignment to channel frame boundary
        pre_trigger -= (pre_trigger % scope_active_count); 
        if (pre_trigger == 0) pre_trigger = scope_active_count;

        // Apply hysteresis to trigger thresholds to reject baseline noise
        uint16_t thresh = (uint16_t)((scope_trig_level_v / PICOLAB_ADC_FULL_SCALE_V) * 4095.0f);
        uint16_t hysteresis = 100;
        uint16_t thresh_high = (thresh + hysteresis < 4095) ? thresh + hysteresis : 4095;
        uint16_t thresh_low  = (thresh > hysteresis) ? thresh - hysteresis : 0;

        while (hunt_index < current_index) {
            if ((hunt_index % scope_active_count) == target_ch_offset) {
                uint16_t val = raw_buffer[hunt_index];
                bool is_triggered = false;
                
                // Arm trigger when signal crosses hysteresis threshold, fire on main threshold
                if (scope_trig_rising) {
                    if (val <= thresh_low) trigger_armed = true;
                    if (trigger_armed && val >= thresh_high) is_triggered = true;
                } else {
                    if (val >= thresh_high) trigger_armed = true;
                    if (trigger_armed && val <= thresh_low) is_triggered = true;
                }

                if (is_triggered) {
                    // Only accept trigger if we have collected enough pre-trigger history
                    if (hunt_index >= pre_trigger) {
                        scope_triggered = true;
                        trigger_index = hunt_index - pre_trigger;
                        trigger_index -= (trigger_index % scope_active_count);
                        stop_index = trigger_index + scope_current_samples;

                        // Abort if acquisition will run past end of capture buffer
                        if (stop_index > CAPTURE_BUF_SIZE) {
                            adc_run(false);
                            dma_channel_abort(scope_dma_chan);
                            adc_set_round_robin(0); 
                            scope_triggered = false;
                            trigger_armed = false;
                            hunt_index = CAPTURE_BUF_SIZE;
                        }
                        break;
                    } else {
                        trigger_armed = false;
                    }
                }
            }
            hunt_index++;
        }

        // Auto mode timeout handler (forces trigger if no edges found)
        if (!scope_triggered && scope_mode == 2) {
            uint32_t timeout_ms = (uint32_t)(scope_timebase_ms * 10.0f) + 100;
            if (timeout_ms < 200) timeout_ms = 200; 

            bool buffer_full = (!dma_channel_is_busy(scope_dma_chan)) && (current_index >= CAPTURE_BUF_SIZE);
            
            if ((to_ms_since_boot(get_absolute_time()) - auto_hunt_start_ms > timeout_ms) || buffer_full) {
                if (current_index >= scope_current_samples) {
                    scope_triggered = true;
                    trigger_index = current_index - scope_current_samples;
                    trigger_index -= (trigger_index % scope_active_count);
                    stop_index = current_index; 
                }
            }
        }
    } else {
        // Wait for DMA to reach calculated stop index
        if (current_index >= stop_index || !dma_channel_is_busy(scope_dma_chan)) {
            adc_run(false);
            dma_channel_abort(scope_dma_chan);
            adc_set_round_robin(0); 

            // Copy captured slice into finalized display buffer
            memcpy((void*)scope_buffer, (void*)&raw_buffer[trigger_index], scope_current_samples * sizeof(uint16_t));

            scope_data_ready = true;
            hunt_index = CAPTURE_BUF_SIZE; 
        }
    }
}

/**
 * Entry point for Core 1. Dedicated to high-frequency acquisition (ADC/DMA & Logic sampling)
 * to keep signal capturing decoupled from network processing on Core 0.
 */
void core1_entry(void) {
    flash_safe_execute_core_init(); // Lets core 0 pause this core while it writes the flash
    // Overclock the ADC by clocking it directly from the system PLL
    uint32_t sys_hz = clock_get_hz(clk_sys);
    clock_configure(clk_adc,
                    0,
                    CLOCKS_CLK_ADC_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS,
                    sys_hz,
                    sys_hz);
    adc_init();
    
    // Initialize standard ADC pins
    for (int i = 0; i < NUM_ANALOG_CHANNELS; i++) {
        if (is_analog_channel_available(i) && PICOLAB_ADC_GPIOS[i] != PICOLAB_UNUSED_PIN) {
            adc_gpio_init(PICOLAB_ADC_GPIOS[i]);
        }
    }

#if PICOLAB_HAS_ADJ_RAIL
    // Initialize power supply telemetry ADC pins
    adc_gpio_init(PSU_ADC_PIN_ADJ_I);
    adc_gpio_init(PSU_ADC_PIN_3V3_I);
    adc_gpio_init(PSU_ADC_PIN_5V_I);
    adc_gpio_init(PSU_ADC_PIN_ADJ_V);
#endif

    // Setup DMA channel for continuous oscilloscope capture
    scope_dma_chan = dma_claim_unused_channel(true);
    dma_channel_config c = dma_channel_get_default_config(scope_dma_chan);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_dreq(&c, DREQ_ADC);
    
    dma_channel_configure(scope_dma_chan, &c,
        raw_buffer,      
        &adc_hw->fifo,   
        MAX_SCOPE_SAMPLES, 
        false            
    );
    adc_fifo_setup(true, true, 1, false, false);

    // init logic analyzer
    logic_hardware_init();

    // Main routine (Core 1)
    while(1) {
        core1_heartbeat++;
        if (scope_rearm_requested) {
            // Reset scope state and clear DMA. The old capture is dropped before the request is
            // cleared, and the new settings are read after that, so core 0 never sees a mix.
            scope_data_ready = false;
            __dmb();
            scope_rearm_requested = false;
            __dmb();
            adc_run(false);
            dma_channel_abort(scope_dma_chan);
            adc_set_round_robin(0);
            
            scope_triggered = false;
            trigger_index = 0;
            stop_index = 0;
            trigger_armed = false;
            
            // Calculate required ADC clock divider based on timebase
            float total_time_s = (scope_timebase_ms * 10.0f) / 1000.0f;
            float fs = MAX_SCOPE_SAMPLES / total_time_s; 
            scope_current_samples = MAX_SCOPE_SAMPLES;

            if (fs >= 2000000.0f) {
                fs = 2000000.0f; 
                scope_current_samples = (int)(fs * total_time_s);
                scope_current_samples -= (scope_current_samples % scope_active_count); 
                // Keep 2 MS/s at any ADC clock; a period of (1 + div) cycles is 96 at 192 MHz.
                adc_set_clkdiv((float)clock_get_hz(clk_adc) / fs - 1.0f);
            } else {
                adc_set_clkdiv(fminf((float)clock_get_hz(clk_adc) / fs, 65535.0f));
            }

            scope_start_capture();
        } else if (scope_stop_requested) {
            scope_stop_requested = false;
            adc_run(false);
            dma_channel_abort(scope_dma_chan);
            adc_set_round_robin(0);
        }

        scope_task();
        logic_task();

        // Update standard telemetry only when scope or logic analyzer are not capturing
        if (!scope_running && !logic_running) {
            for(int i = 0; i < NUM_ANALOG_CHANNELS; i++) {
                if (!is_analog_channel_available(i)) {
                    shared_analog[i] = 0;
                    continue;
                }
                adc_select_input(logical_adc_to_hw_input(i));
                shared_analog[i] = adc_read();
            }

#if PICOLAB_HAS_ADJ_RAIL
            float raw;
            
            // Read power supply voltages and currents
            adc_select_input(PSU_ADC_PIN_5V_I - 40);
            raw = (adc_read() / 4095.0f) * 3.0f;
            shared_psu_real[0] = (uint16_t)(raw * PSU_SCALE_CURRENT * 1000.0f);

            adc_select_input(PSU_ADC_PIN_3V3_I - 40);
            raw = (adc_read() / 4095.0f) * 3.0f;
            shared_psu_real[1] = (uint16_t)(raw * PSU_SCALE_CURRENT * 1000.0f);

            adc_select_input(PSU_ADC_PIN_ADJ_I - 40);
            raw = (adc_read() / 4095.0f) * 3.0f;
            shared_psu_real[2] = (uint16_t)(raw * PSU_SCALE_CURRENT * 1000.0f);

            adc_select_input(PSU_ADC_PIN_ADJ_V - 40);
            raw = (adc_read() / 4095.0f) * 3.0f;
            shared_psu_real[3] = (uint16_t)(raw * PSU_SCALE_VOLTAGE * 1000.0f);
#endif
            core1_reading_count++;
        }
        
        shared_digital = read_logic_bus_state();
        if (!logic_running) {
            sleep_us(10);
        }
    }
}

/* TinyUSB CDC & USB Network Callbacks */

/**
 * Detects 1200 baud connection toggle (Arduino-style bootloader reset trick).
 */
void tud_cdc_line_coding_cb(uint8_t itf, cdc_line_coding_t const* p_line_coding) {
    (void) itf;
    if (p_line_coding->bit_rate == 1200) {
        reboot_to_bootsel_pending = true;
    }
}

// Push pending network packets to the USB stack
void usb_network_flush_tx(void) {
    while (tx_pbuf_head != tx_pbuf_tail) {
        struct pbuf *q = tx_pbuf_queue[tx_pbuf_tail];
        if (!tud_network_can_xmit(q->tot_len)) break;
        tx_pbuf_tail = (tx_pbuf_tail + 1) % TX_PBUF_QUEUE_LEN;
        tud_network_xmit(q, 0);
    }
}

// Releases packets that can no longer be delivered, e.g. after the cable was unplugged
static void usb_network_drop_tx(void) {
    while (tx_pbuf_head != tx_pbuf_tail) {
        pbuf_free(tx_pbuf_queue[tx_pbuf_tail]);
        tx_pbuf_tail = (tx_pbuf_tail + 1) % TX_PBUF_QUEUE_LEN;
    }
}

// Queue packet for USB transmission and increment reference counter
static err_t linkoutput_fn(struct netif *netif, struct pbuf *p) {
    (void) netif;
    if (!tud_ready()) return ERR_USE;

    int next_head = (tx_pbuf_head + 1) % TX_PBUF_QUEUE_LEN;
    if (next_head == tx_pbuf_tail) return ERR_USE; 

    /* Increment reference counter to avoid deep memory copies during stack bridging */
    pbuf_ref(p); 
    tx_pbuf_queue[tx_pbuf_head] = p;
    tx_pbuf_head = next_head;

    return ERR_OK; 
}

// ARP resolution for IPv4 packets
static err_t ip4_output_fn(struct netif *netif, struct pbuf *p, const ip4_addr_t *addr) {
    return etharp_output(netif, p, addr);
}

// Configure lwIP network interface parameters
static err_t netif_init_cb(struct netif *netif) {
    LWIP_ASSERT("netif != NULL", (netif != NULL));
    netif->mtu = 1500; // CFG_TUD_NET_MTU also counts the 14-byte Ethernet header
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP | NETIF_FLAG_UP;
    netif->state = NULL;
    netif->name[0] = 'E';
    netif->name[1] = 'X';
    netif->linkoutput = linkoutput_fn;
    netif->output = ip4_output_fn;
    return ERR_OK;
}

// Bring up the lwIP stack and default network interface
static void init_lwip(void) {
    struct netif *netif = &netif_data;
    lwip_init();
    
    netif->hwaddr_len = sizeof(tud_network_mac_address);
    memcpy(netif->hwaddr, tud_network_mac_address, sizeof(tud_network_mac_address));
    netif->hwaddr[5] ^= 0x01;

    netif = netif_add(netif, &ipaddr, &netmask, &gateway, NULL, netif_init_cb, ethernet_input);
    netif_set_default(netif);
    netif_set_link_up(netif);
}

// Resolve local domains to the Pico's IP address
static bool dns_query_proc(const char *name, ip4_addr_t *addr) {
    if (strcasecmp(name, "pico.lab") == 0 || strcasecmp(name, "www.pico.lab") == 0) {
        *addr = ipaddr;
        return true;
    }
    if (strncasecmp(name, "wpad", 4) == 0) {
        *addr = ipaddr;
        return true;
    }
    return false;
}

void tud_network_init_cb(void) {
    usb_network_drop_tx();
}

// Pass incoming USB network packets to lwIP
bool tud_network_recv_cb(const uint8_t *src, uint16_t size) {
    struct netif *netif = &netif_data;
    if (size) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, size, PBUF_POOL);
        if (p == NULL) {
            tud_network_recv_renew();
            return true; 
        }
        pbuf_take(p, src, size);
        if (netif->input(p, netif) != ERR_OK) {
            pbuf_free(p);
        }
        tud_network_recv_renew();
    }
    return true;
}

// Copy packet data to USB transmit buffer
uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg) {
    struct pbuf *p = (struct pbuf *) ref;
    (void) arg;
    uint16_t len = pbuf_copy_partial(p, dst, p->tot_len, 0);
    pbuf_free(p); 
    return len;
}

/* HTTP CGI Handlers for web dashboard interactions */

// HTTP CGI: Set GPIO pin high or low
const char * cgi_toggle_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    int target_pin = query_value_int(iNumParams, pcParam, pcValue, "pin", -1);
    int target_state = query_value_int(iNumParams, pcParam, pcValue, "state", -1);

    if (debug_probe_pin_owned(target_pin)) return "/debug_probe_busy.json";
    if (!is_valid_pin_index(target_pin) || (target_state != 0 && target_state != 1)) return "/invalid-command.json";
    board_write_pin(target_pin, target_state == 1);
    return "/ok.json";
}

// PWM settings. Both pins of a slice share its frequency, while the duty is kept per pin.
#define PWM_DEFAULT_FREQ_HZ 1000u
#define PWM_MAX_PERIOD 65535u
static uint8_t pwm_duty_percent[NUM_MANAGED_PINS];
static uint32_t pwm_slice_period[NUM_PWM_SLICES]; // 0 = frequency not set yet

// Picks the smallest clock divider (in 1/16 steps) whose period fits the 16-bit counter,
// which gives the finest duty steps. Frequencies out of reach are clamped.
static void pwm_calculate(uint32_t clock_hz, uint32_t freq_hz, uint32_t *div16, uint32_t *period) {
    uint64_t scaled_clock = (uint64_t)clock_hz * 16u;
    uint64_t limit = (uint64_t)freq_hz * PWM_MAX_PERIOD;
    uint64_t div = (scaled_clock + limit - 1u) / limit;
    if (div < 16u) div = 16u;
    if (div > 4095u) div = 4095u;
    uint64_t counts = scaled_clock / (div * freq_hz);
    if (counts < 2u) counts = 2u;
    if (counts > PWM_MAX_PERIOD) counts = PWM_MAX_PERIOD;
    *div16 = (uint32_t)div;
    *period = (uint32_t)counts;
}

// The divider and counter cannot go below this frequency, about 12 Hz at 192 MHz
uint32_t core_pwm_min_hz(void) {
    const uint32_t slowest = 4095u * PWM_MAX_PERIOD;
    return (uint32_t)(((uint64_t)clock_get_hz(clk_sys) * 16u + slowest - 1u) / slowest);
}

static bool pwm_pin_active(int pin_index) {
    return gpio_get_function(MANAGED_PINS[pin_index]) == GPIO_FUNC_PWM;
}

static void pwm_apply_duty(int pin_index) {
    uint8_t phys_pin = MANAGED_PINS[pin_index];
    uint32_t period = pwm_slice_period[pwm_gpio_to_slice_num(phys_pin)];
    pwm_set_gpio_level(phys_pin, (uint16_t)(period * pwm_duty_percent[pin_index] / 100u));
}

static void pwm_set_pin_duty(int pin_index, int percent) {
    agent_pin_changed(pin_index);
    pwm_duty_percent[pin_index] = (uint8_t)(percent < 0 ? 0 : percent > 100 ? 100 : percent);
    if (pwm_pin_active(pin_index)) pwm_apply_duty(pin_index);
}

// Sets the frequency of the pin's slice and returns the one actually reached
static float pwm_set_pin_frequency(int pin_index, uint32_t freq_hz) {
    uint slice_num = pwm_gpio_to_slice_num(MANAGED_PINS[pin_index]);
    uint32_t div16, period;
    agent_pin_changed(pin_index);
    pwm_calculate(clock_get_hz(clk_sys), freq_hz ? freq_hz : 1u, &div16, &period);
    pwm_slice_period[slice_num] = period;
    pwm_set_clkdiv_int_frac4(slice_num, (uint8_t)(div16 / 16u), (uint8_t)(div16 % 16u));
    pwm_set_wrap(slice_num, (uint16_t)(period - 1u));

    // The duty is relative to the period, so the other pin on this slice needs a new level too
    for (int i = 0; i < NUM_MANAGED_PINS; i++) {
        if (pwm_pin_active(i) && pwm_gpio_to_slice_num(MANAGED_PINS[i]) == slice_num) pwm_apply_duty(i);
    }
    return (float)clock_get_hz(clk_sys) * 16.0f / ((float)div16 * (float)period);
}

// Configure pin as input, output, or PWM. Returns false for an unknown mode.
static bool config_pin_mode(int pin_index, uint8_t phys_pin, const char* mode) {
    agent_pin_changed(pin_index);
    if (strcmp(mode, "in") == 0) {
        gpio_init(phys_pin);
        board_set_pin_direction(pin_index, false);
    } else if (strcmp(mode, "out") == 0) {
        gpio_init(phys_pin);
        board_set_pin_direction(pin_index, true);
    } else if (strcmp(mode, "pwm") == 0) {
        uint slice_num = pwm_gpio_to_slice_num(phys_pin);
        pwm_duty_percent[pin_index] = 0;
        if (pwm_slice_period[slice_num] == 0) pwm_set_pin_frequency(pin_index, PWM_DEFAULT_FREQ_HZ);
        pwm_apply_duty(pin_index);
        pwm_set_enabled(slice_num, true);
        gpio_put(phys_pin, 0);
        board_set_pin_direction(pin_index, true);
        gpio_set_function(phys_pin, GPIO_FUNC_PWM);
    } else {
        return false;
    }
    return true;
}

static void config_pin_pull(int pin_index, uint8_t phys_pin, bool pull_up) {
    (void)phys_pin;
    board_set_pin_pull(pin_index, pull_up);
}

// Reads an optional whole number. Returns false if it is there but not from minimum to maximum.
static bool query_optional_int(int param_count, char *params[], char *values[], const char *key,
                               unsigned int minimum, unsigned int maximum, int *value) {
    const char *text = query_value(param_count, params, values, key);
    unsigned int parsed = 0;
    *value = -1;
    if (!text) return true;
    if (!parse_uint_auto(text, &parsed) || parsed < minimum || parsed > maximum) return false;
    *value = (int)parsed;
    return true;
}

// HTTP CGI: Apply advanced pin configurations (mode, PWM, drive strength, pull).
// Everything is checked first, so a refused request changes nothing.
const char * cgi_config_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    int target_pin = query_value_int(iNumParams, pcParam, pcValue, "pin", -1);
    int pwm_duty, drive, pwm_freq;
    if (debug_probe_pin_owned(target_pin)) return "/debug_probe_busy.json";
    if (!is_valid_pin_index(target_pin) ||
        !query_optional_int(iNumParams, pcParam, pcValue, "pwm_duty", 0, 100, &pwm_duty) ||
        !query_optional_int(iNumParams, pcParam, pcValue, "pwm_freq", (int)core_pwm_min_hz(), (int)(clock_get_hz(clk_sys) / 2u), &pwm_freq) ||
        !query_optional_int(iNumParams, pcParam, pcValue, "drive", 2, 12, &drive)) return "/invalid-command.json";
    if (drive != -1 && drive != 2 && drive != 4 && drive != 8 && drive != 12) return "/invalid-command.json";

    const char *mode = query_value(iNumParams, pcParam, pcValue, "mode");
    const char *pull = query_value(iNumParams, pcParam, pcValue, "pull");
    if (mode && strcmp(mode, "in") && strcmp(mode, "out") && strcmp(mode, "pwm")) return "/invalid-command.json";
    if (pull && strcmp(pull, "up") && strcmp(pull, "hi-z")) return "/invalid-command.json";
    if (!mode && !pull && pwm_duty < 0 && pwm_freq < 0 && drive < 0) return "/invalid-command.json";

    uint8_t phys_pin = MANAGED_PINS[target_pin];
    if (mode) config_pin_mode(target_pin, phys_pin, mode);
    if (pull) config_pin_pull(target_pin, phys_pin, strcmp(pull, "up") == 0);
    if (pwm_freq > 0) pwm_set_pin_frequency(target_pin, (uint32_t)pwm_freq);
    if (pwm_duty >= 0) pwm_set_pin_duty(target_pin, pwm_duty);
    if (drive > 0) set_gpio_drive_strength(phys_pin, drive);
    return "/ok.json";
}

// HTTP CGI: Queue system commands like reboot
const char * cgi_system_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    const char *cmd = query_value(iNumParams, pcParam, pcValue, "cmd");
    return queue_system_command(cmd) ? "/ok.json" : "/invalid-command.json";
}

// HTTP CGI: Apply the physical UART baud rate
const char * cgi_uart_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    const char *action = query_value(iNumParams, pcParam, pcValue, "action");
    if (action && strcmp(action, "setup") == 0) {
        int baud;
        if (!query_optional_int(iNumParams, pcParam, pcValue, "baud", UART_MIN_BAUD_HZ, UART_MAX_BAUD_HZ, &baud) ||
            baud < 0) return "/invalid-command.json";
        if (current_post_connection || uart_tx_head != uart_tx_tail) return "/uart-busy.json";
        uart_apply_config((uint32_t)baud);
        return "/ok.json";
    }
    return "/invalid-command.json";
}

// HTTP CGI: Control adjustable power supply rails
const char * cgi_power_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    const char *output = query_value(iNumParams, pcParam, pcValue, "output");
    const char *state_val = query_value(iNumParams, pcParam, pcValue, "state");
    const char *voltage_val = query_value(iNumParams, pcParam, pcValue, "voltage");
    const char *limit_val = query_value(iNumParams, pcParam, pcValue, "limit");

    if (!output) return "/invalid-command.json";
    int actions = (state_val != NULL) + (voltage_val != NULL) + (limit_val != NULL);
    if (strcmp(output, "all") == 0 && actions == 0) {
        psu_refresh_telemetry();
        return "/ok.json";
    }
    if (actions != 1) return "/invalid-command.json";
    if (state_val) {
        bool enabled = false;
        if (!parse_on_off_value(state_val, &enabled)) return "/invalid-command.json";
        if (strcmp(output, "adj") && strcmp(output, "all") &&
            strcmp(output, "5v") && strcmp(output, "3v3")) return "/invalid-command.json";
        return psu_set_rail_state(output, enabled) ? "/ok.json" : "/power-error.json";
    }
    if (strcmp(output, "adj") != 0) return "/invalid-command.json";
    if (voltage_val) {
        char *end = NULL;
        float voltage = strtof(voltage_val, &end);
        if (end == voltage_val || *end != '\0' || !isfinite(voltage)) return "/invalid-command.json";
        if (!psu_adj_voltage_valid(voltage)) return "/invalid-command.json";
        return psu_set_adj_voltage(voltage) ? "/ok.json" : "/power-error.json";
    }
    unsigned int limit = 0;
    if (!parse_uint_auto(limit_val, &limit) || !psu_adj_current_valid(limit)) return "/invalid-command.json";
    return psu_set_adj_current(limit) ? "/ok.json" : "/power-error.json";
}

// HTTP CGI: Update oscilloscope trigger and timebase settings
const char * cgi_scope_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    const char *run_val = query_value(iNumParams, pcParam, pcValue, "run");
    if (run_val) scope_running = atoi(run_val) != 0;

    int trig_ch = query_value_int(iNumParams, pcParam, pcValue, "trig_ch", scope_trig_ch);
    if (!is_analog_channel_available(trig_ch)) trig_ch = 0;
    scope_trig_ch = trig_ch;
    scope_trig_level_v = clamp_float(query_value_float(iNumParams, pcParam, pcValue, "trig_level", scope_trig_level_v),
                                     0.0f, PICOLAB_ADC_FULL_SCALE_V);
    scope_trig_rising = query_value_int(iNumParams, pcParam, pcValue, "trig_edge", scope_trig_rising);
    // Limits in ms/div; the capture length is derived from this and must never reach zero
    float timebase_ms = clamp_float(query_value_float(iNumParams, pcParam, pcValue, "tb", scope_timebase_ms),
                                    0.01f, 100.0f);
    scope_timebase_ms = timebase_ms;
    scope_x_offset_ms = clamp_float(query_value_float(iNumParams, pcParam, pcValue, "x_off", scope_x_offset_ms),
                                    -10.0f * timebase_ms, 10.0f * timebase_ms);
    scope_mode = query_value_int(iNumParams, pcParam, pcValue, "mode", scope_mode);
    if (scope_mode < 0 || scope_mode > 2) scope_mode = 0;

    // The trigger channel is always captured, so there is at least one active channel
    uint8_t requested_mask = (uint8_t)(query_value_int(iNumParams, pcParam, pcValue, "mask", scope_active_mask) |
                                       (1 << trig_ch));
    uint8_t mask = 0;
    uint8_t count = 0;
    for (int b = 0; b < NUM_ANALOG_CHANNELS; b++) {
        if ((requested_mask & (1u << b)) && is_analog_channel_available(b)) {
            mask |= (uint8_t)(1u << b);
            count++;
        }
    }
    scope_active_mask = mask;
    scope_active_count = count;
    __dmb();

    if (scope_running) {
        // Core 1 only picks up the settings above when it restarts the capture
        scope_stop_requested = false;
        scope_rearm_requested = true;
    } else {
        scope_rearm_requested = false;
        scope_stop_requested = true;
    }
    return "/ok.json";
}

// HTTP CGI: Update logic analyzer settings
const char * cgi_logic_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    int trig_pin = query_value_int(iNumParams, pcParam, pcValue, "trig_pin", logic_trig_pin);
    logic_trig_pin = is_valid_pin_index(trig_pin) ? trig_pin : 0; // Core 1 uses this as an index
    logic_trig_rising = query_value_int(iNumParams, pcParam, pcValue, "trig_edge", logic_trig_rising);
    // The PIO divider is 16 bits wide
    float clock_hz = (float)clock_get_hz(clk_sys);
    logic_sample_rate_hz = clamp_float(query_value_float(iNumParams, pcParam, pcValue, "rate", logic_sample_rate_hz),
                                       ceilf(clock_hz / 65535.0f), clock_hz);
    logic_generation = (uint32_t)query_value_int(iNumParams, pcParam, pcValue, "gen", (int)logic_generation);

    const char *run_val = query_value(iNumParams, pcParam, pcValue, "run");
    if (run_val) {
        int new_run = atoi(run_val);
        if (new_run) {
            for (int i = 0; i < NUM_MANAGED_PINS; i++) {
                if (!debug_probe_pin_owned(i)) board_set_pin_direction(i, false);
            }
        }
        logic_send_state = 0;
        critical_section_enter_blocking(&logic_lock);
        logic_data_ready = false;
        logic_running = new_run != 0;
        logic_rearm_requested = new_run != 0;
        critical_section_exit(&logic_lock);
    }

    return "/ok.json";
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Convert hex string to byte array. Rejects incomplete pairs, other characters and excess data.
static bool parse_hex_string(const char *hex, uint8_t *out_buf, size_t max_len, size_t *out_len) {
    *out_len = 0;
    if (!hex || !hex[0]) return true;

    while (hex[0]) {
        int hi = hex_nibble(hex[0]);
        int lo = hex_nibble(hex[1]);
        if (hex[1] == '\0' || hi < 0 || lo < 0) {
            return false;
        }
        if (*out_len >= max_len) {
            return false;
        }
        out_buf[(*out_len)++] = (uint8_t)((hi << 4) | lo);
        hex += 2;
    }

    return true;
}

// Converts raw binary bytes into a formatted uppercase hexadecimal string
static void bytes_to_hex(const uint8_t *data, size_t len, char *out, size_t out_len) {
    if (!out_len) return;
    size_t pos = 0;
    for (size_t i = 0; i < len && pos + 2 < out_len; i++) {
        int written = snprintf(out + pos, out_len - pos, "%02X", data[i]);
        if (written <= 0) break;
        pos += (size_t)written;
    }
    if (pos < out_len) out[pos] = '\0';
}

static void i2c0_apply_config(uint32_t baud_hz) {
    i2c_deinit(PICOLAB_I2C0_ID);
    i2c_init(PICOLAB_I2C0_ID, baud_hz);
    gpio_set_function(PICOLAB_I2C0_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(PICOLAB_I2C0_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(PICOLAB_I2C0_SDA_PIN);
    gpio_pull_up(PICOLAB_I2C0_SCL_PIN);
    i2c0_baud_hz = baud_hz;
    i2c0_configured = true;
}

// Open-drain access for bus recovery: the lines are only ever pulled low or released
static void i2c0_line_low(uint gpio_pin) {
    gpio_put(gpio_pin, 0);
    gpio_set_dir(gpio_pin, GPIO_OUT);
    sleep_us(5);
}

static void i2c0_line_release(uint gpio_pin) {
    gpio_set_dir(gpio_pin, GPIO_IN);
    sleep_us(5);
}

// Clocks out frozen target peripherals keeping the SDA bus low, then ends with a STOP condition.
static void i2c0_bus_unstick(void) {
    gpio_init(PICOLAB_I2C0_SDA_PIN);
    gpio_init(PICOLAB_I2C0_SCL_PIN);
    sleep_us(5);

    for (int i = 0; i < 9 && !gpio_get(PICOLAB_I2C0_SDA_PIN); i++) {
        i2c0_line_low(PICOLAB_I2C0_SCL_PIN);
        i2c0_line_release(PICOLAB_I2C0_SCL_PIN);
    }

    i2c0_line_low(PICOLAB_I2C0_SCL_PIN);
    i2c0_line_low(PICOLAB_I2C0_SDA_PIN);
    i2c0_line_release(PICOLAB_I2C0_SCL_PIN);
    i2c0_line_release(PICOLAB_I2C0_SDA_PIN);
}

static void i2c0_recover_after_error(void) {
    i2c0_bus_unstick();
    i2c0_apply_config(i2c0_baud_hz);
}

// The timeout restarts for every byte. It allows for the address and data byte at the current
// speed, plus a margin for targets that stretch the clock.
static uint i2c0_byte_timeout_us(uint margin_us) {
    return margin_us + 20u * 1000000u / i2c0_baud_hz;
}

// Returns len, or a negative error after recovering the bus.
static int i2c0_write(uint8_t addr, const uint8_t *data, size_t len, bool nostop) {
    if (!i2c0_configured) i2c0_apply_config(i2c0_baud_hz);
    int ret = i2c_write_timeout_per_char_us(PICOLAB_I2C0_ID, addr, data, len, nostop,
                                            i2c0_byte_timeout_us(I2C_XFER_TIMEOUT_US));
    if (ret == (int)len) return ret;
    i2c0_recover_after_error();
    return ret < 0 ? ret : PICO_ERROR_IO; // The target refused one of the data bytes
}

static int i2c0_read(uint8_t addr, uint8_t *data, size_t len) {
    if (!i2c0_configured) i2c0_apply_config(i2c0_baud_hz);
    int ret = i2c_read_timeout_per_char_us(PICOLAB_I2C0_ID, addr, data, len, false,
                                           i2c0_byte_timeout_us(I2C_XFER_TIMEOUT_US));
    if (ret == (int)len) return ret;
    i2c0_recover_after_error();
    return ret < 0 ? ret : PICO_ERROR_IO;
}

static const char *i2c0_error_text(int err) {
    if (err == PICO_ERROR_TIMEOUT) return "timeout, check pull-ups and wiring";
    if (err == PICO_ERROR_IO) return "data byte not acknowledged";
    return "no response from address";
}

// Collects responding addresses. Returns the count, or a negative error if the bus is stuck.
static int i2c0_scan(uint8_t found[I2C_SCAN_MAX_DEVICES]) {
    if (!i2c0_configured) i2c0_apply_config(i2c0_baud_hz);
    int count = 0;
    int timeouts = 0;
    for (int addr = 0x08; addr < 0x78; ++addr) {
        uint8_t rxdata;
        int ret = i2c_read_timeout_per_char_us(PICOLAB_I2C0_ID, (uint8_t)addr, &rxdata, 1, false,
                                               i2c0_byte_timeout_us(I2C_SCAN_TIMEOUT_US));
        if (ret == PICO_ERROR_TIMEOUT) {
            i2c0_recover_after_error();
            if (++timeouts == 3) return PICO_ERROR_TIMEOUT;
            continue;
        }
        timeouts = 0;
        if (ret >= 0) found[count++] = (uint8_t)addr;
    }
    return count;
}

// Sends tx and then reads rx while chip select stays low. rx_while_sending may be NULL.
static void spi0_transfer(uint cs_pin, const uint8_t *tx, size_t tx_len, uint8_t *rx_while_sending,
                          uint8_t pad, uint8_t *rx, size_t rx_len) {
    if (!spi0_configured) spi0_apply_config(spi0_baud_hz);

    int managed_index = -1;
    for (int i = 0; i < NUM_MANAGED_PINS; i++) {
        if (MANAGED_PINS[i] == cs_pin) managed_index = i;
    }
    // Set the idle level first so that enabling the output does not select the device
    if (managed_index >= 0) {
        board_write_pin(managed_index, true);
    } else {
        gpio_put(cs_pin, 1);
        gpio_set_dir(cs_pin, GPIO_OUT);
        gpio_set_function(cs_pin, GPIO_FUNC_SIO);
    }

    gpio_put(cs_pin, 0);
    if (tx_len && rx_while_sending) spi_write_read_blocking(PICOLAB_SPI_ID, tx, rx_while_sending, tx_len);
    else if (tx_len) spi_write_blocking(PICOLAB_SPI_ID, tx, tx_len);
    if (rx_len) spi_read_blocking(PICOLAB_SPI_ID, pad, rx, rx_len);
    gpio_put(cs_pin, 1);
}

// HTTP CGI: I2C bus setup, scanning, and transfers
const char * cgi_i2c_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    if (bus_event_count == BUS_EVENT_QUEUE_SIZE) return "/bus-busy.json";
    bus_request_id = (unsigned int)query_value_int(iNumParams, pcParam, pcValue, "id", 0);
    const char *action = query_value(iNumParams, pcParam, pcValue, "action");
    if (!action) return "/ok.json";

    if (strcmp(action, "setup") == 0) {
        int baud = query_value_int(iNumParams, pcParam, pcValue, "baud", 100000);
        if (baud < (int)I2C_MIN_BAUD_HZ || baud > (int)I2C_MAX_BAUD_HZ) {
            queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C speed must be %u-%u Hz\",\"err\":-5}",
                                 I2C_MIN_BAUD_HZ, I2C_MAX_BAUD_HZ);
            return "/ok.json";
        }
        i2c0_apply_config((uint32_t)baud);
        queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C setup at %d Hz on GPIO%d/GPIO%d\"}", baud, PICOLAB_I2C0_SDA_PIN, PICOLAB_I2C0_SCL_PIN);
        return "/ok.json";
    }

    if (strcmp(action, "scan") == 0) {
        uint8_t found[I2C_SCAN_MAX_DEVICES];
        int count = i2c0_scan(found);
        if (count < 0) {
            queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C scan failed: %s\",\"err\":%d}", i2c0_error_text(count), count);
            return "/ok.json";
        }
        char addrs[I2C_SCAN_MAX_DEVICES * 4 + 1] = "";
        size_t pos = 0;
        for (int i = 0; i < count; i++) {
            pos += (size_t)snprintf(addrs + pos, sizeof(addrs) - pos, i ? ",%d" : "%d", found[i]);
        }
        queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C scan done (%d device%s)\",\"found\":[%s]}",
                             count, (count == 1) ? "" : "s", addrs);
        return "/ok.json";
    }

    bool is_write = strcmp(action, "write") == 0;
    bool is_writeread = strcmp(action, "writeread") == 0;
    if (!is_write && !is_writeread && strcmp(action, "read") != 0) {
        queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"Unknown I2C action\",\"err\":-6}");
        return "/ok.json";
    }

    int addr = query_value_int(iNumParams, pcParam, pcValue, "addr", 0);
    if (addr < 0x08 || addr > 0x77) {
        queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"Invalid I2C address\",\"err\":-2}");
        return "/ok.json";
    }

    uint8_t buf[128];
    size_t len = 0;
    if (!parse_hex_string(query_value(iNumParams, pcParam, pcValue, "data"), buf, sizeof(buf), &len)) {
        queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"Invalid hex payload (up to %u full byte pairs like 0A1B)\",\"err\":-3}", (unsigned)sizeof(buf));
        return "/ok.json";
    }

    int rlen = is_write ? 1 : query_value_int(iNumParams, pcParam, pcValue, "rlen", 1);
    if (rlen < 1 || rlen > (int)sizeof(buf)) {
        queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C read length must be 1-%u\",\"err\":-7}", (unsigned)sizeof(buf));
        return "/ok.json";
    }

    if (is_write || is_writeread) {
        if (len == 0) {
            queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C write requires TX bytes\",\"err\":-4}");
            return "/ok.json";
        }
        int ret = i2c0_write((uint8_t)addr, buf, len, is_writeread);
        if (ret < 0) {
            queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C write failed: %s\",\"err\":%d}", i2c0_error_text(ret), ret);
            return "/ok.json";
        }
        if (is_write) {
            queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C write ok\",\"bytes\":%d}", ret);
            return "/ok.json";
        }
    }

    int ret = i2c0_read((uint8_t)addr, buf, (size_t)rlen);
    if (ret < 0) {
        queue_bus_event_json("{\"bus\":\"i2c\",\"msg\":\"I2C read failed: %s\",\"err\":%d}", i2c0_error_text(ret), ret);
        return "/ok.json";
    }
    char hex_out[2 * sizeof(buf) + 1];
    bytes_to_hex(buf, (size_t)ret, hex_out, sizeof(hex_out));
    queue_bus_event_json("{\"bus\":\"i2c\",\"rx\":\"%s\",\"bytes\":%d}", hex_out, ret);
    return "/ok.json";
}

// HTTP CGI: SPI bus setup and transfers
const char * cgi_spi_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    if (bus_event_count == BUS_EVENT_QUEUE_SIZE) return "/bus-busy.json";
    bus_request_id = (unsigned int)query_value_int(iNumParams, pcParam, pcValue, "id", 0);
    const char *action = query_value(iNumParams, pcParam, pcValue, "action");
    if (!action) return "/ok.json";

    if (strcmp(action, "setup") == 0) {
        int baud = query_value_int(iNumParams, pcParam, pcValue, "baud", 1000000);
        if (baud < (int)SPI_MIN_BAUD_HZ || baud > (int)SPI_MAX_BAUD_HZ) {
            queue_bus_event_json("{\"bus\":\"spi\",\"msg\":\"SPI speed must be %u-%u Hz\",\"err\":-5}",
                                 SPI_MIN_BAUD_HZ, SPI_MAX_BAUD_HZ);
            return "/ok.json";
        }
        spi0_apply_config((uint32_t)baud);
        queue_bus_event_json("{\"bus\":\"spi\",\"msg\":\"SPI setup at %d Hz on GPIO%d/GPIO%d/GPIO%d\"}", baud, PICOLAB_SPI_SCK_PIN, PICOLAB_SPI_MOSI_PIN, PICOLAB_SPI_MISO_PIN);
        return "/ok.json";
    }

    bool is_write = strcmp(action, "write") == 0;
    bool is_read = strcmp(action, "read") == 0;
    if (!is_write && !is_read && strcmp(action, "writeread") != 0) {
        queue_bus_event_json("{\"bus\":\"spi\",\"msg\":\"Unknown SPI action\",\"err\":-6}");
        return "/ok.json";
    }

    uint8_t tx[128];
    size_t len = 0;
    if (!is_read && !parse_hex_string(query_value(iNumParams, pcParam, pcValue, "data"), tx, sizeof(tx), &len)) {
        queue_bus_event_json("{\"bus\":\"spi\",\"msg\":\"Invalid hex payload (up to %u full byte pairs like 0A1B)\",\"err\":-3}", (unsigned)sizeof(tx));
        return "/ok.json";
    }

    uint8_t rx[128];
    int rlen = is_write ? 0 : query_value_int(iNumParams, pcParam, pcValue, "rlen", 1);
    int pad = query_value_int(iNumParams, pcParam, pcValue, "send", 0);
    if (rlen < 0 || rlen > (int)sizeof(rx) || pad < 0 || pad > 255) {
        queue_bus_event_json("{\"bus\":\"spi\",\"msg\":\"SPI read length must be 0-%u and the pad byte 0-255\",\"err\":-7}", (unsigned)sizeof(rx));
        return "/ok.json";
    }

    spi0_transfer(PICOLAB_SPI_DEFAULT_CS_PIN, tx, len, NULL, (uint8_t)pad, rx, (size_t)rlen);
    if (is_write) {
        queue_bus_event_json("{\"bus\":\"spi\",\"msg\":\"SPI write ok\",\"bytes\":%u}", (unsigned)len);
    } else {
        char hex_out[2 * sizeof(rx) + 1];
        bytes_to_hex(rx, (size_t)rlen, hex_out, sizeof(hex_out));
        queue_bus_event_json("{\"bus\":\"spi\",\"rx\":\"%s\",\"bytes\":%d}", hex_out, rlen);
    }
    return "/ok.json";
}

// Command Line Interface (CLI) over CDC USB Serial

// Outputs a raw string to the USB CDC interface
static void cli_puts_raw(const char *text) {
    if (!tud_cdc_connected() || !text) return;
    cli_write_all(text, strlen(text));
}

// Outputs a string followed by a carriage return and line feed
static void cli_puts_line(const char *text) {
    cli_puts_raw(text);
    cli_puts_raw("\r\n");
}

// Formats and outputs a string using printf-style arguments
static void cli_printf(const char *format, ...) {
    char buf[512];
    va_list args;
    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    cli_puts_raw(buf);
}

// Displays the standard CLI prompt indicator
static void cli_print_prompt(void) {
    cli_puts_raw("pico> ");
}

// Parses an unsigned integer: decimal, or hex with a 0x prefix or hex letters. No sign, no octal.
static bool parse_uint_auto(const char *text, unsigned int *value) {
    if (!text || hex_nibble(text[0]) < 0) return false;

    char *end = NULL;
    errno = 0;
    unsigned long parsed = strtoul(text, &end, 10);
    if (*end != '\0') {
        errno = 0;
        parsed = strtoul(text, &end, 16);
        if (*end != '\0') return false;
    }
    if (errno == ERANGE || parsed > UINT32_MAX) return false;
    *value = (unsigned int)parsed;
    return true;
}

// Converts a CLI pin token (e.g., "D2" or "2") into a valid managed pin index
static int cli_managed_pin_index(const char *token) {
    if (!token || !token[0]) return -1;
    if (token[0] == 'D' || token[0] == 'd') {
        int idx = atoi(token + 1) - 1;
        return is_valid_pin_index(idx) ? idx : -1;
    }
    int idx = atoi(token) - 1;
    return is_valid_pin_index(idx) ? idx : -1;
}

// Converts a CLI ADC token (e.g., "A1" or "1") into a valid analog channel index
static int cli_adc_channel_index(const char *token) {
    if (!token || !token[0]) return -1;
    if (token[0] == 'A' || token[0] == 'a') {
        int idx = atoi(token + 1) - 1;
        return (idx >= 0 && idx < NUM_ANALOG_CHANNELS) ? idx : -1;
    }
    int idx = atoi(token) - 1;
    return (idx >= 0 && idx < NUM_ANALOG_CHANNELS) ? idx : -1;
}

// Pushes data to the USB CDC interface and waits while the host is reading. Output is dropped once
// a terminal holds the port open without reading, as waiting would freeze the network as well.
#define CLI_STALL_TIMEOUT_MS 100
static void cli_write_all(const char *data, size_t len) {
    static bool stalled = false;
    if (!tud_cdc_connected() || !data || len == 0) return;

    size_t sent = 0;
    uint32_t last_progress = to_ms_since_boot(get_absolute_time());
    while (sent < len && tud_cdc_connected()) {
        uint32_t written = tud_cdc_write(data + sent, len - sent);
        if (written > 0) {
            sent += written;
            stalled = false;
            last_progress = to_ms_since_boot(get_absolute_time());
            continue;
        }
        if (stalled) return;
        if (to_ms_since_boot(get_absolute_time()) - last_progress >= CLI_STALL_TIMEOUT_MS) {
            stalled = true;
            return;
        }
        watchdog_service();
        tud_task();
        tud_cdc_write_flush();
    }
    tud_cdc_write_flush();
}

static void cli_print_help(void) {
    cli_puts_line("Commands:");
    cli_puts_line("  help");
    cli_puts_line("  gpio status");
    cli_puts_line("  gpio read Dn");
    cli_puts_line("  gpio write Dn 0|1");
    cli_puts_line("  gpio mode Dn in|out|pwm");
    cli_puts_line("  gpio pull Dn up|hi-z");
    cli_puts_line("  gpio drive Dn 2|4|8|12");
    cli_puts_line("  gpio pwm Dn duty <0-100>");
    cli_puts_line("  gpio pwm Dn freq <hz>");
    cli_puts_line("  adc read A<n>");
    cli_puts_line("  adc all");
    cli_puts_line("  power status");
    cli_puts_line("  power on | off");
    cli_puts_line("  power 5v on | off");
    cli_puts_line("  power 3v3 on | off");
    cli_puts_line("  power adj on | off");
    cli_puts_line("  power adj voltage <volts>   (0.8-5.0)");
    cli_puts_line("  power adj current <mA>");
    cli_puts_line("  i2c setup [baud]   (5000-1000000)");
    cli_puts_line("  i2c scan");
    cli_puts_line("  i2c write <addr> <hex>");
    cli_puts_line("  i2c read <addr> [rlen]");
    cli_puts_line("  i2c wr <addr> <hex> [rlen]");
    cli_puts_line("  spi setup [baud]   (5000-10000000)");
    cli_puts_line("  spi write <hex> [cs=<gpio>]");
    cli_puts_line("  spi read [rlen] [send=00] [cs=<gpio>]   (cs: default pin or D1-D8 GPIO)");
    cli_puts_line("  probe status | reset | release   (release frees D7/D8 after a debugger quit)");
    cli_puts_line("  sys vreg [mV]   (core voltage, 1000-1300 in steps of 50)");
    cli_puts_line("  sys loop [reset]   (longest stall of each main-loop task)");
    cli_puts_line("  sys info | reboot | bootsel");
}

// Queries hardware registers and linker boundaries to report system health/stats
static void cli_print_sysinfo(void) {
#ifndef SYSINFO_BASE
#define SYSINFO_BASE 0x40000000
#endif
    uint32_t chip_id = *(volatile uint32_t *)(SYSINFO_BASE);
    uint8_t chip_rev = (chip_id >> 28) & 0xF;
    const char* chip_name = "Unknown";
    uint32_t flash_used_bytes = (uint32_t)(&__flash_binary_end - &__flash_binary_start);
    float flash_used_mb = (float)flash_used_bytes / (1024.0f * 1024.0f);

#if defined(PICO_RP2350)
    uint32_t pkg = *(volatile uint32_t *)(SYSINFO_BASE + 4);
    chip_name = ((pkg & 1) == 0) ? "RP2350B" : "RP2350A";
#elif defined(PICO_RP2040)
    chip_name = "RP2040";
#else
    chip_name = "RP-Unknown";
#endif

    cli_printf("FW: Pico.Lab v%s\r\n", PICOLAB_FIRMWARE_VERSION);
    cli_printf("Board: %s\r\n", PICOLAB_BOARD_NAME);
    cli_printf("Chip: %s (rev %u)\r\n", chip_name, chip_rev);
    cli_printf("Serial: %s\r\n", global_serial_str);
    cli_printf("Flash: %lu MB (%.2f MB used)\r\n", global_flash_mb, flash_used_mb);
    cli_printf("Clock: %lu MHz, core %u mV\r\n", clock_get_hz(clk_sys) / 1000000,
               1000u + 50u * (unsigned int)(vreg_get_voltage() - VREG_VOLTAGE_1_00));
    cli_printf("Last reset: %s\r\n", last_reset_by_watchdog ? "watchdog timeout (firmware stopped responding)" : "normal");
    cli_printf("ADC scale: 0..%.1f V (%d ch)\r\n", PICOLAB_ADC_FULL_SCALE_V, PICOLAB_ADC_ACTIVE_CHANNELS);
}

// Retrieves and formats power rail telemetry
static void cli_print_power_status(void) {
    if (!PICOLAB_HAS_ADJ_RAIL) {
        cli_puts_line("Power control is not available on this board.");
        return;
    }

    psu_refresh_telemetry();
    cli_printf("Power rails: 5V=%s 3V3=%s ADJ=%s\r\n",
               psu_5v_enabled ? "on" : "off",
               psu_3v3_enabled ? "on" : "off",
               !psu_adj_state_known ? "unknown" : psu_adj_enabled ? "on" : "off");
    if (psu_adj_voltage_known) cli_printf("ADJ voltage setpoint: %.2f V\r\n", psu_adj_voltage_mv / 1000.0f);
    else cli_puts_line("ADJ voltage setpoint: unknown");
    if (psu_adj_current_known) cli_printf("ADJ current limit: %u mA\r\n", psu_adj_current_ma);
    else cli_puts_line("ADJ current limit: unknown");
    cli_printf("Telemetry: 5V=%u mA 3V3=%u mA ADJ=%u mA @ %.2f V\r\n",
               shared_psu_mock[0], shared_psu_mock[1], shared_psu_mock[2],
               shared_psu_mock[3] / 1000.0f);
}

// CLI handler for 'power' commands
static void cli_cmd_power(int argc, char *argv[]) {
    if (!PICOLAB_HAS_ADJ_RAIL) {
        cli_puts_line("ERR: power control is only available on custom hardware.");
        return;
    }

    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        cli_print_power_status();
        return;
    }

    if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0) {
        if (!psu_set_rail_state("all", strcmp(argv[1], "on") == 0)) cli_puts_line("ERR: power state unknown; check the physical output.");
        cli_print_power_status();
        return;
    }

    if (strcmp(argv[1], "5v") == 0 || strcmp(argv[1], "3v3") == 0 || strcmp(argv[1], "adj") == 0) {
        if (argc < 3) {
            cli_puts_line("ERR: power rail needs on/off, or adj needs voltage/current.");
            return;
        }

        if (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0) {
            if (!psu_set_rail_state(argv[1], strcmp(argv[2], "on") == 0)) cli_puts_line("ERR: power state unknown; check the physical output.");
            cli_print_power_status();
            return;
        }

        if (strcmp(argv[1], "adj") == 0 && strcmp(argv[2], "voltage") == 0) {
            if (argc < 4) {
                cli_puts_line("ERR: power adj voltage needs a value.");
                return;
            }
            char *end = NULL;
            float volts = strtof(argv[3], &end);
            if (end == argv[3] || *end != '\0' || !psu_adj_voltage_valid(volts)) {
                cli_printf("ERR: voltage must be %.1f to %.1f V.\r\n",
                           PICOLAB_RAIL_VOUT_MIN_MV / 1000.0, PICOLAB_RAIL_VOUT_MAX_MV / 1000.0);
                return;
            }
            if (!psu_set_adj_voltage(volts)) cli_puts_line("ERR: power voltage not confirmed.");
            cli_print_power_status();
            return;
        }

        if (strcmp(argv[1], "adj") == 0 && strcmp(argv[2], "current") == 0) {
            if (argc < 4) {
                cli_puts_line("ERR: power adj current needs a value.");
                return;
            }
            unsigned int limit = 0;
            if (!parse_uint_auto(argv[3], &limit) || !psu_adj_current_valid(limit)) {
                cli_puts_line("ERR: current limit must be 50 to 5000 mA in steps of 50.");
                return;
            }
            if (!psu_set_adj_current(limit)) cli_puts_line("ERR: power current limit not confirmed.");
            cli_print_power_status();
            return;
        }
    }

    cli_puts_line("ERR: unknown power command.");
}

// CLI handler for 'gpio' commands
static void cli_cmd_gpio(int argc, char *argv[]) {
    if (argc < 2) {
        cli_print_help();
        return;
    }

    if (strcmp(argv[1], "status") == 0) {
        for (int i = 0; i < NUM_MANAGED_PINS; i++) {
            uint8_t phys_pin = MANAGED_PINS[i];
            cli_printf("D%d (GPIO%u) = %u\r\n", i+1, phys_pin, gpio_get(phys_pin) ? 1u : 0u);
        }
        return;
    }

    if (argc < 3) {
        cli_puts_line("ERR: missing pin. Example: gpio read D2");
        return;
    }

    int pin_idx = cli_managed_pin_index(argv[2]);
    if (!is_valid_pin_index(pin_idx)) {
        cli_puts_line("ERR: invalid managed pin. Use D1-D8.");
        return;
    }

    uint8_t phys_pin = MANAGED_PINS[pin_idx];

    if (debug_probe_pin_owned(pin_idx) && strcmp(argv[1], "read") != 0) {
        cli_puts_line("ERR: pin is in use by the SWD debug probe.");
        return;
    }

    if (strcmp(argv[1], "read") == 0) {
        cli_printf("D%d = %s\r\n", pin_idx+1, gpio_get(phys_pin) ? "HIGH" : "LOW");
    } else if (strcmp(argv[1], "write") == 0) {
        if (argc < 4) {
            cli_puts_line("ERR: gpio write needs a value (0 or 1).");
            return;
        }
        unsigned int level = 0;
        if (!parse_uint_auto(argv[3], &level) || level > 1) {
            cli_puts_line("ERR: gpio write needs a value (0 or 1).");
            return;
        }
        board_write_pin(pin_idx, level != 0);
        busy_wait_us_32(1); // Let the input path follow the new level
        cli_printf("D%d <- %s\r\n", pin_idx+1, gpio_get(phys_pin) ? "HIGH" : "LOW");
    } else if (strcmp(argv[1], "mode") == 0) {
        if (argc < 4) {
            cli_puts_line("ERR: gpio mode needs in, out, or pwm.");
            return;
        }
        if (!config_pin_mode(pin_idx, phys_pin, argv[3])) {
            cli_puts_line("ERR: gpio mode needs in, out, or pwm.");
            return;
        }
        cli_printf("D%d mode set to %s\r\n", pin_idx+1, argv[3]);
    } else if (strcmp(argv[1], "pull") == 0) {
        if (argc < 4) {
            cli_puts_line("ERR: gpio pull needs up or hi-z.");
            return;
        }
        bool pull_up = strcmp(argv[3], "up") == 0;
        if (strcmp(argv[3], "up") != 0 && strcmp(argv[3], "hi-z") != 0) {
            cli_puts_line("ERR: gpio pull needs up or hi-z.");
            return;
        }
        config_pin_pull(pin_idx, phys_pin, pull_up);
        cli_printf("D%d pull set to %s\r\n", pin_idx+1, argv[3]);
    } else if (strcmp(argv[1], "drive") == 0) {
        if (argc < 4) {
            cli_puts_line("ERR: gpio drive needs 2, 4, 8, or 12.");
            return;
        }
        int drive = atoi(argv[3]);
        if (!set_gpio_drive_strength(phys_pin, drive)) {
            cli_puts_line("ERR: drive must be 2, 4, 8, or 12.");
            return;
        }
        cli_printf("D%d drive set to %d mA\r\n", pin_idx+1, drive);
    } else if (strcmp(argv[1], "pwm") == 0) {
        if (argc < 5) {
            cli_puts_line("ERR: gpio pwm needs duty or freq plus a value.");
            return;
        }
        bool set_duty = strcmp(argv[3], "duty") == 0;
        if (!set_duty && strcmp(argv[3], "freq") != 0) {
            cli_puts_line("ERR: gpio pwm needs duty or freq.");
            return;
        }
        unsigned int value = 0;
        if (!parse_uint_auto(argv[4], &value) || (set_duty ? value > 100 : value == 0)) {
            cli_puts_line(set_duty ? "ERR: PWM duty must be 0-100." : "ERR: invalid PWM frequency.");
            return;
        }
        // Changing one setting of a running PWM pin keeps the other one
        if (!pwm_pin_active(pin_idx)) config_pin_mode(pin_idx, phys_pin, "pwm");
        if (set_duty) {
            pwm_set_pin_duty(pin_idx, (int)value);
            cli_printf("D%d PWM duty = %u%%\r\n", pin_idx+1, value);
        } else {
            float actual = pwm_set_pin_frequency(pin_idx, value);
            cli_printf("D%d PWM frequency = %.1f Hz\r\n", pin_idx+1, (double)actual);
        }
    } else {
        cli_puts_line("ERR: unknown gpio command.");
    }
}

// CLI handler for 'adc' commands
static void cli_cmd_adc(int argc, char *argv[]) {
    if (argc < 2) {
        cli_puts_line("ERR: adc needs read or all.");
        return;
    }

    if (strcmp(argv[1], "all") == 0) {
        for (int i = 0; i < NUM_ANALOG_CHANNELS; i++) {
            if (!is_analog_channel_available(i)) continue;
            float volts = analog_raw_to_volts(shared_analog[i]);
            cli_printf("A%d = %u raw, %.3f V\r\n", i+1, shared_analog[i], volts);
        }
        return;
    }

    if (strcmp(argv[1], "read") == 0 && argc >= 3) {
        int ch = cli_adc_channel_index(argv[2]);
        if (ch < 0 || !is_analog_channel_available(ch)) {
            cli_puts_line("ERR: invalid ADC channel for this board.");
            return;
        }
        float volts = analog_raw_to_volts(shared_analog[ch]);
        cli_printf("A%d = %u raw, %.3f V\r\n", ch+1, shared_analog[ch], volts);
        return;
    }

    cli_puts_line("ERR: adc command not understood.");
}

// CLI handler for 'sys' commands
static void cli_cmd_sys(int argc, char *argv[]) {
    if (argc < 2) {
        cli_print_help();
        return;
    }

    if (strcmp(argv[1], "info") == 0) {
        cli_print_sysinfo();
    } else if (strcmp(argv[1], "loop") == 0) {
        bool reset = argc >= 3 && strcmp(argv[2], "reset") == 0;
        for (int i = 0; i < STAGE_COUNT; i++) {
            if (reset) stage_max_us[i] = 0;
            else cli_printf("  %-7s max %lu us\r\n", stage_names[i], (unsigned long)stage_max_us[i]);
        }
        if (reset) {
            rp2040_usb_stale_recoveries = 0;
            cli_puts_line("Loop statistics cleared.");
        } else {
            cli_printf("  usb stale buffers recovered: %lu\r\n", (unsigned long)rp2040_usb_stale_recoveries);
        }
    } else if (strcmp(argv[1], "vreg") == 0) {
        unsigned int mv = 1000 + 50 * (unsigned int)(vreg_get_voltage() - VREG_VOLTAGE_1_00);
        if (argc >= 3) {
            unsigned int requested = 0;
            unsigned int minimum = (clock_get_hz(clk_sys) > 200000000u) ? 1150 : 1100;
            if (!parse_uint_auto(argv[2], &requested) || requested < 1000 || requested > 1300 ||
                requested % 50 != 0) {
                cli_puts_line("ERR: voltage must be 1000-1300 mV in steps of 50.");
                return;
            }
            if (requested < minimum) {
                cli_printf("ERR: at %lu MHz the core voltage must be at least %u mV.\r\n",
                           clock_get_hz(clk_sys) / 1000000, minimum);
                return;
            }
            vreg_set_voltage(VREG_VOLTAGE_1_00 + (requested - 1000) / 50);
            sleep_ms(1);
            mv = requested;
        }
        cli_printf("Core voltage: %u mV, clock: %lu MHz\r\n", mv, clock_get_hz(clk_sys) / 1000000);
    } else if (queue_system_command(argv[1])) {
        if (strcmp(argv[1], "bootsel") == 0) cli_puts_line("BOOTSEL reboot scheduled.");
        else if (strcmp(argv[1], "about") == 0) cli_puts_line("System information sent to the dashboard.");
        else cli_puts_line("Reboot scheduled.");
    } else {
        cli_puts_line("ERR: unknown sys command.");
    }
}

// Parses a CLI number and reports values outside the given range
static bool cli_parse_range(const char *text, unsigned int minimum, unsigned int maximum, unsigned int *value) {
    unsigned int parsed = 0;
    if (!parse_uint_auto(text, &parsed) || parsed < minimum || parsed > maximum) {
        cli_printf("ERR: '%s' must be a number from %u to %u.\r\n", text, minimum, maximum);
        return false;
    }
    *value = parsed;
    return true;
}

// CLI handler for 'i2c' commands
static void cli_cmd_i2c(int argc, char *argv[]) {
    if (argc < 2) {
        cli_puts_line("ERR: i2c needs setup, scan, read, write, or wr.");
        return;
    }

    if (strcmp(argv[1], "setup") == 0) {
        unsigned int baud = 100000;
        if (argc >= 3 && !cli_parse_range(argv[2], I2C_MIN_BAUD_HZ, I2C_MAX_BAUD_HZ, &baud)) return;
        i2c0_apply_config(baud);
        cli_printf("I2C setup at %u Hz on GPIO%d/GPIO%d\r\n", baud, PICOLAB_I2C0_SDA_PIN, PICOLAB_I2C0_SCL_PIN);
        return;
    }

    if (strcmp(argv[1], "scan") == 0) {
        uint8_t found[I2C_SCAN_MAX_DEVICES];
        int count = i2c0_scan(found);
        if (count < 0) {
            cli_printf("ERR: I2C scan failed: %s (%d)\r\n", i2c0_error_text(count), count);
        } else if (count == 0) {
            cli_puts_line("I2C scan: no devices found.");
        } else {
            cli_printf("I2C scan: %d device%s:", count, (count == 1) ? "" : "s");
            for (int i = 0; i < count; i++) cli_printf(" 0x%02X", found[i]);
            cli_puts_line("");
        }
        return;
    }

    bool is_write = strcmp(argv[1], "write") == 0;
    bool is_wr = strcmp(argv[1], "wr") == 0;
    if (!is_write && !is_wr && strcmp(argv[1], "read") != 0) {
        cli_puts_line("ERR: i2c needs setup, scan, read, write, or wr.");
        return;
    }
    if (argc < 3 || (argc < 4 && (is_write || is_wr))) {
        cli_puts_line("ERR: i2c needs an address, and write/wr also need hex data.");
        return;
    }

    unsigned int addr = 0;
    if (!parse_uint_auto(argv[2], &addr) || addr < 0x08 || addr > 0x77) {
        cli_puts_line("ERR: invalid I2C address.");
        return;
    }

    uint8_t buf[128];
    unsigned int rlen = 1;
    const char *rlen_text = is_wr ? (argc >= 5 ? argv[4] : NULL) : (argc >= 4 ? argv[3] : NULL);
    if (!is_write && rlen_text && !cli_parse_range(rlen_text, 1, sizeof(buf), &rlen)) return;

    if (is_write || is_wr) {
        size_t len = 0;
        if (!parse_hex_string(argv[3], buf, sizeof(buf), &len)) {
            cli_puts_line("ERR: invalid hex payload.");
            return;
        }
        int ret = i2c0_write((uint8_t)addr, buf, len, is_wr);
        if (ret < 0) {
            cli_printf("ERR: I2C write failed: %s (%d)\r\n", i2c0_error_text(ret), ret);
            return;
        }
        if (is_write) {
            cli_printf("I2C write ok (%d bytes)\r\n", ret);
            return;
        }
    }

    int ret = i2c0_read((uint8_t)addr, buf, rlen);
    if (ret < 0) {
        cli_printf("ERR: I2C read failed: %s (%d)\r\n", i2c0_error_text(ret), ret);
        return;
    }
    char hex_out[2 * sizeof(buf) + 1];
    bytes_to_hex(buf, (size_t)ret, hex_out, sizeof(hex_out));
    cli_printf("I2C 0x%02X -> %s\r\n", addr, hex_out);
}

// CLI handler for 'spi' commands
static void cli_cmd_spi(int argc, char *argv[]) {
    if (argc < 2) {
        cli_puts_line("ERR: spi needs setup, write, or read.");
        return;
    }

    if (strcmp(argv[1], "setup") == 0) {
        unsigned int baud = 1000000;
        if (argc >= 3 && !cli_parse_range(argv[2], SPI_MIN_BAUD_HZ, SPI_MAX_BAUD_HZ, &baud)) return;
        spi0_apply_config(baud);
        cli_printf("SPI setup at %u Hz on GPIO%d/GPIO%d/GPIO%d\r\n", baud, PICOLAB_SPI_SCK_PIN, PICOLAB_SPI_MOSI_PIN, PICOLAB_SPI_MISO_PIN);
        return;
    }

    bool is_write = strcmp(argv[1], "write") == 0;
    if (!is_write && strcmp(argv[1], "read") != 0) {
        cli_puts_line("ERR: unknown spi command.");
        return;
    }
    if (is_write && argc < 3) {
        cli_puts_line("ERR: spi write needs hex data.");
        return;
    }

    uint8_t buf[128];
    unsigned int cs_pin = PICOLAB_SPI_DEFAULT_CS_PIN;
    unsigned int send_val = 0;
    unsigned int rlen = 1;
    for (int i = is_write ? 3 : 2; i < argc; i++) {
        if (strncmp(argv[i], "cs=", 3) == 0) {
            if (!cli_parse_range(argv[i] + 3, 0, NUM_BANK0_GPIOS - 1, &cs_pin)) return;
        } else if (strncmp(argv[i], "send=", 5) == 0) {
            if (!cli_parse_range(argv[i] + 5, 0, 0xFF, &send_val)) return;
        } else if (!is_write && i == 2) {
            if (!cli_parse_range(argv[i], 1, sizeof(buf), &rlen)) return;
        } else {
            cli_printf("ERR: unknown spi option '%s'.\r\n", argv[i]);
            return;
        }
    }

    // Other pins belong to on-board functions such as the power regulator or the level shifters
    bool cs_allowed = cs_pin == PICOLAB_SPI_DEFAULT_CS_PIN;
    for (int i = 0; i < NUM_MANAGED_PINS; i++) {
        if (MANAGED_PINS[i] != cs_pin) continue;
        if (debug_probe_pin_owned(i)) {
            cli_puts_line("ERR: SPI chip select is in use by the SWD debug probe.");
            return;
        }
        cs_allowed = true;
    }
    if (!cs_allowed) {
        cli_printf("ERR: cs must be GPIO%d or the GPIO number of D1-D%d (see gpio status).\r\n",
                   PICOLAB_SPI_DEFAULT_CS_PIN, NUM_MANAGED_PINS);
        return;
    }

    if (is_write) {
        size_t len = 0;
        if (!parse_hex_string(argv[2], buf, sizeof(buf), &len)) {
            cli_puts_line("ERR: invalid hex payload.");
            return;
        }
        spi0_transfer(cs_pin, buf, len, NULL, 0, NULL, 0);
        cli_printf("SPI write ok (%u bytes)\r\n", (unsigned)len);
        return;
    }

    spi0_transfer(cs_pin, NULL, 0, NULL, (uint8_t)send_val, buf, rlen);
    char hex_out[2 * sizeof(buf) + 1];
    bytes_to_hex(buf, rlen, hex_out, sizeof(hex_out));
    cli_printf("SPI -> %s\r\n", hex_out);
}

// CLI handler for 'probe' commands
static void cli_cmd_probe(int argc, char *argv[]) {
    debug_probe_stats_t stats;
    debug_probe_get_stats(&stats);

    if (argc >= 2 && strcmp(argv[1], "reset") == 0) {
        debug_probe_reset_stats();
        uart_rx_ring_overruns = 0;
        cli_puts_line("Probe statistics cleared.");
        return;
    }
    if (argc >= 2 && strcmp(argv[1], "release") == 0) {
        debug_probe_disconnect();
        cli_puts_line("Probe released D7 and D8.");
        return;
    }
    if (argc >= 2 && strcmp(argv[1], "status") != 0) {
        cli_puts_line("ERR: probe needs status, reset or release.");
        return;
    }

    cli_printf("SWD probe: %s (D%d=SWCLK, D%d=SWDIO)\r\n",
               stats.connected ? "connected" : "idle",
               DEBUG_PROBE_SWCLK_INDEX + 1, DEBUG_PROBE_SWDIO_INDEX + 1);
    cli_printf("DAP packets: %u, last %u us, max %u us\r\n",
               (unsigned)stats.packets, (unsigned)stats.last_us, (unsigned)stats.max_us);
    cli_printf("UART RX overruns: %u\r\n", (unsigned)uart_rx_ring_overruns);
}

// Take user input and route it to the corresponding CLI command
static void cli_execute_line(char *line) {
    char *argv[12] = {0};
    int argc = 0;

    for (char *tok = strtok(line, " \t\r\n"); tok && argc < 12; tok = strtok(NULL, " \t\r\n")) {
        argv[argc++] = tok;
    }

    if (argc == 0) return;

    if (strcmp(argv[0], "help") == 0 || strcmp(argv[0], "?") == 0) cli_print_help();
    else if (strcmp(argv[0], "gpio") == 0) cli_cmd_gpio(argc, argv);
    else if (strcmp(argv[0], "adc") == 0) cli_cmd_adc(argc, argv);
    else if (strcmp(argv[0], "power") == 0) cli_cmd_power(argc, argv);
    else if (strcmp(argv[0], "sys") == 0 || strcmp(argv[0], "system") == 0) cli_cmd_sys(argc, argv);
    else if (strcmp(argv[0], "i2c") == 0) cli_cmd_i2c(argc, argv);
    else if (strcmp(argv[0], "spi") == 0) cli_cmd_spi(argc, argv);
    else if (strcmp(argv[0], "probe") == 0) cli_cmd_probe(argc, argv);
    else cli_puts_line("ERR: unknown command. Type 'help'.");
}

// Core task to handle receiving keys and rendering the CLI shell over USB
static void cli_usb_task(void) {
    static bool banner_sent = false;

    if (!tud_cdc_connected()) {
        cli_rx_len = 0;
        banner_sent = false;
        return;
    }

    if (!banner_sent) {
        cli_puts_line("PicoLab CLI ready. Type 'help'.");
        cli_print_prompt();
        banner_sent = true;
    }

    while (tud_cdc_available()) {
        uint8_t ch = 0;
        uint32_t count = tud_cdc_read(&ch, 1);
        if (count == 0) break;

        // Process Enter key to submit command
        if (ch == '\r' || ch == '\n') {
            cli_puts_raw("\r\n");
            if (cli_rx_len > 0) {
                cli_rx_buffer[cli_rx_len] = '\0';
                cli_execute_line(cli_rx_buffer);
                cli_rx_len = 0;
                cli_print_prompt();
            }
            continue;
        }

        // Process Backspace key
        if (ch == 0x08 || ch == 0x7F) {
            if (cli_rx_len > 0) {
                cli_rx_len--;
                cli_puts_raw("\b \b");
            }
            continue;
        }

        // Store standard characters to command buffer
        if (cli_rx_len < CLI_RX_BUF_SIZE - 1) {
            cli_rx_buffer[cli_rx_len++] = (char)ch;
            cli_write_all((const char *)&ch, 1);
        } else {
            cli_puts_line("ERR: line too long.");
            cli_rx_len = 0;
            cli_print_prompt();
        }
    }
}

static void hw_uart_rx_irq_handler(void) {
    while (uart_is_readable(PICOLAB_UART_ID)) {
        uint8_t byte = (uint8_t)uart_get_hw(PICOLAB_UART_ID)->dr;
        agent_uart_ring[agent_uart_received % AGENT_UART_RING_SIZE] = byte;
        agent_uart_received++;
        uint16_t next = (uint16_t)((uart_rx_ring_head + 1) % UART_RX_RING_SIZE);
        if (next == uart_rx_ring_tail) {
            uart_rx_ring_overruns++;
        } else {
            uart_rx_ring[uart_rx_ring_head] = byte;
            uart_rx_ring_head = next;
        }
    }
}

// Configures hardware UART for routing to the web dashboard
static void hw_uart_bridge_init(void) {
    uart_init(PICOLAB_UART_ID, uart_baud_hz);
    uart_set_format(PICOLAB_UART_ID, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(PICOLAB_UART_ID, true);
    gpio_set_function(PICOLAB_UART_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(PICOLAB_UART_RX_PIN, GPIO_FUNC_UART);
    gpio_pull_up(PICOLAB_UART_TX_PIN);
    gpio_pull_up(PICOLAB_UART_RX_PIN);

    irq_set_exclusive_handler(UART_IRQ_NUM(PICOLAB_UART_ID), hw_uart_rx_irq_handler);
    irq_set_enabled(UART_IRQ_NUM(PICOLAB_UART_ID), true);
    uart_set_irq_enables(PICOLAB_UART_ID, true, false);
}

// Moves bytes captured by the RX interrupt into the buffer sent to the browser
static void hw_uart_rx_task(void) {
    while (uart_rx_ring_tail != uart_rx_ring_head && uart_rx_len < UART_RX_BUF_SIZE - 1) {
        uart_rx_buffer[uart_rx_len++] = (char)uart_rx_ring[uart_rx_ring_tail];
        uart_rx_ring_tail = (uint16_t)((uart_rx_ring_tail + 1) % UART_RX_RING_SIZE);
        has_new_uart_data = true;
        uart_rx_last_us = time_us_32();
    }
}

// Writes pending buffer data out over hardware UART TX
static void hw_uart_tx_task(void) {
    while (uart_tx_tail != uart_tx_head && uart_is_writable(PICOLAB_UART_ID)) {
        uart_putc_raw(PICOLAB_UART_ID, uart_tx_buffer[uart_tx_tail]);
        uart_tx_tail = (uart_tx_tail + 1) % UART_TX_BUF_SIZE;
    }
}

// Automation leases. A browser page running a script renews its lease while the script holds
// interfaces. This keeps two pages from automating the same interface, and if the page crashes or
// loses its connection the pins and rail the script used are put into a safe state here.
#define AUTOMATION_LEASES 4
#define AUTOMATION_LEASE_MIN_MS 1000
#define AUTOMATION_LEASE_MAX_MS 30000
typedef struct {
    uint32_t id; // 0 when the entry is free
    uint32_t renewed_ms;
    uint32_t ttl_ms;
    uint32_t ports;
    uint32_t pins;
    bool adj;
} automation_lease_t;
static automation_lease_t automation_leases[AUTOMATION_LEASES];

// Frees the lease and returns false if the adjustable rail could not be turned off
static bool automation_lease_make_safe(automation_lease_t *lease) {
    automation_lease_t ended = *lease;
    memset(lease, 0, sizeof(*lease));
    for (int i = 0; i < NUM_MANAGED_PINS; i++) {
        if ((ended.pins & (1u << i)) && !debug_probe_pin_owned(i)) config_pin_mode(i, MANAGED_PINS[i], "in");
    }
    return !ended.adj || !PICOLAB_HAS_ADJ_RAIL || psu_set_rail_state("adj", false);
}

static void automation_lease_task(void) {
    uint32_t now = to_ms_since_boot(get_absolute_time());
    for (int i = 0; i < AUTOMATION_LEASES; i++) {
        automation_lease_t *lease = &automation_leases[i];
        if (lease->id && now - lease->renewed_ms >= lease->ttl_ms) automation_lease_make_safe(lease);
    }
}

// HTTP CGI: action=start claims interfaces, renew keeps them, end frees them, safe also resets outputs
const char * cgi_lease_handler(int iIndex, int iNumParams, char *pcParam[], char *pcValue[]) {
    (void)iIndex;
    const char *action = query_value(iNumParams, pcParam, pcValue, "action");
    const char *id_text = query_value(iNumParams, pcParam, pcValue, "id");
    uint32_t id = id_text ? strtoul(id_text, NULL, 10) : 0;
    uint32_t ports = (uint32_t)query_value_int(iNumParams, pcParam, pcValue, "ports", 0);
    uint32_t pins = (uint32_t)query_value_int(iNumParams, pcParam, pcValue, "pins", 0);
    bool adj = query_value_int(iNumParams, pcParam, pcValue, "adj", 0) == 1;
    int ttl = query_value_int(iNumParams, pcParam, pcValue, "ttl", AUTOMATION_LEASE_MIN_MS);
    if (!action || !id) return "/invalid-command.json";
    if (ttl < AUTOMATION_LEASE_MIN_MS) ttl = AUTOMATION_LEASE_MIN_MS;
    if (ttl > AUTOMATION_LEASE_MAX_MS) ttl = AUTOMATION_LEASE_MAX_MS;

    automation_lease_task();
    automation_lease_t *lease = NULL, *unused = NULL;
    bool conflict = false;
    for (int i = 0; i < AUTOMATION_LEASES; i++) {
        automation_lease_t *entry = &automation_leases[i];
        if (entry->id == id) lease = entry;
        else if (!entry->id) unused = entry;
        else if (entry->ports & ports) conflict = true;
    }

    if (strcmp(action, "end") == 0) {
        if (lease) memset(lease, 0, sizeof(*lease));
        return "/ok.json";
    }
    if (strcmp(action, "safe") == 0) {
        // Without a lease the outputs were already made safe when it expired
        return !lease || automation_lease_make_safe(lease) ? "/ok.json" : "/power-error.json";
    }
    if (strcmp(action, "start") == 0) {
        if (conflict) return "/lease-busy.json";
        if (!lease) lease = unused;
        if (!lease) return "/lease-busy.json";
        memset(lease, 0, sizeof(*lease));
        lease->id = id;
        lease->ports = ports;
    } else if (strcmp(action, "renew") != 0) {
        return "/invalid-command.json";
    } else if (!lease) {
        return "/lease-lost.json";
    }
    lease->renewed_ms = to_ms_since_boot(get_absolute_time());
    lease->ttl_ms = (uint32_t)ttl;
    // Only ever added to, so a late request cannot make the firmware forget a pin
    lease->pins |= pins;
    lease->adj |= adj;
    return "/ok.json";
}

// HTTP request origin checks. Any website open in the browser can send requests to this address,
// so commands are only taken from the device's own page or from tools that are not a browser.

// Finds a header and returns its value, or NULL. Headers end at the first empty line.
const char *http_header(const char *headers, size_t length, const char *name, size_t *value_length) {
    size_t name_length = strlen(name);
    const char *end = headers + length;
    for (const char *line = headers; line < end;) {
        const char *line_end = memchr(line, '\n', (size_t)(end - line));
        const char *next = line_end ? line_end + 1 : end;
        if (!line_end) line_end = end;
        while (line_end > line && line_end[-1] == '\r') line_end--;
        if ((size_t)(line_end - line) > name_length && line[name_length] == ':' &&
            strncasecmp(line, name, name_length) == 0) {
            const char *value = line + name_length + 1;
            while (value < line_end && (*value == ' ' || *value == '\t')) value++;
            while (line_end > value && (line_end[-1] == ' ' || line_end[-1] == '\t')) line_end--;
            *value_length = (size_t)(line_end - value);
            return value;
        }
        line = next;
    }
    return NULL;
}

// Length of the host in "host", "host:port" or "[ipv6]:port"
static size_t http_host_length(const char *authority, size_t length) {
    const char *end = length && authority[0] == '[' ? memchr(authority, ']', length)
                                                    : memchr(authority, ':', length);
    if (!end) return length;
    return (size_t)(end - authority) + (authority[0] == '[' ? 1 : 0);
}

// Other names could be a website that points its own domain at this address (DNS rebinding)
static bool http_host_allowed(const char *host, size_t length) {
    static const char *const names[] = { "pico.lab", "www.pico.lab", "localhost" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (length == strlen(names[i]) && strncasecmp(host, names[i], length) == 0) return true;
    }
    if (length && host[0] == '[') return true;
    int dots = 0;
    for (size_t i = 0; i < length; i++) {
        if (host[i] == '.') dots++;
        else if (host[i] < '0' || host[i] > '9') return false;
    }
    return dots == 3;
}

bool http_same_origin(const char *headers, size_t length) {
    size_t host_length = 0, origin_length = 0;
    const char *host = http_header(headers, length, "Host", &host_length);
    const char *origin = http_header(headers, length, "Origin", &origin_length);
    if (host) {
        host_length = http_host_length(host, host_length);
        if (!http_host_allowed(host, host_length)) return false;
    }
    if (origin) {
        if (!host || origin_length <= 7 || strncasecmp(origin, "http://", 7) != 0) return false;
        size_t origin_host_length = http_host_length(origin + 7, origin_length - 7);
        if (origin_host_length != host_length || strncasecmp(origin + 7, host, host_length) != 0) return false;
    }
    return true;
}

bool http_origin_allowed(const char *headers, size_t length, bool event_stream) {
    size_t value_length = 0;
    if (!http_same_origin(headers, length)) return false;
    // Browsers leave Origin out of plain GET requests such as links and images. The page adds a
    // header that other sites cannot send; event streams cannot carry one but do have an Origin.
    const char *agent = http_header(headers, length, "User-Agent", &value_length);
    if (agent && value_length >= 7 && strncmp(agent, "Mozilla", 7) == 0) {
        return event_stream ? http_header(headers, length, "Origin", &value_length) != NULL : http_header(headers, length, "X-PicoLab", &value_length) != NULL;
    }
    return true;
}

// HTTP CGI routing map for internal web API
static const tCGI cgi_handlers[] = {
    {"/toggle", cgi_toggle_handler},
    {"/config", cgi_config_handler},
    {"/system", cgi_system_handler},
    {"/uart", cgi_uart_handler},
    {"/power", cgi_power_handler},
    {"/scope", cgi_scope_handler},
    {"/logic", cgi_logic_handler},
    {"/i2c", cgi_i2c_handler},
    {"/spi", cgi_spi_handler},
    {"/lease", cgi_lease_handler}
};

int picolab_http_get_allowed(const char *uri, const char *headers, uint16_t headers_length);
// Called by the web server for each GET request, see the httpd.c step in CMakeLists.txt
int picolab_http_get_allowed(const char *uri, const char *headers, uint16_t headers_length) {
    if (agent_http_owns(uri)) {
        agent_http_check_get(headers, headers_length);
        return true;
    }
    size_t path_length = strcspn(uri, "?");
    for (size_t i = 0; i < sizeof(cgi_handlers) / sizeof(cgi_handlers[0]); i++) {
        if (strlen(cgi_handlers[i].pcCGIName) == path_length &&
            strncmp(uri, cgi_handlers[i].pcCGIName, path_length) == 0) {
            return http_origin_allowed(headers, headers_length, false);
        }
    }
    return true;
}

// Hardware functions for the agent API, see board_core.h

static const char *core_chip_name(void) {
#if defined(PICO_RP2040) && PICO_RP2040
    return "RP2040";
#else
    return (*(volatile uint32_t *)(SYSINFO_BASE + 4) & 1) == 0 ? "RP2350B" : "RP2350A";
#endif
}

void core_info(core_info_t *info) {
    snprintf(info->serial, sizeof(info->serial), "%s", global_serial_str);
    info->version = PICOLAB_FIRMWARE_VERSION;
    info->chip = core_chip_name();
    info->uptime_s = (uint32_t)(time_us_64() / 1000000u);
    info->clock_mhz = clock_get_hz(clk_sys) / 1000000u;
}

uint32_t core_now_ms(void) { return to_ms_since_boot(get_absolute_time()); }

uint32_t core_reserved_ports(void) {
    uint32_t ports = 0;
    automation_lease_task();
    for (int i = 0; i < AUTOMATION_LEASES; i++) {
        if (automation_leases[i].id) ports |= automation_leases[i].ports;
    }
    return ports;
}

bool core_capture_running(void) { return scope_running || logic_running; }

void core_pin_read(int pin, core_pin_t *state) {
    uint8_t phys_pin = MANAGED_PINS[pin];
    uint slice = pwm_gpio_to_slice_num(phys_pin);
    state->mode = pwm_pin_active(pin) ? PIN_MODE_PWM : gpio_is_dir_out(phys_pin) ? PIN_MODE_OUT : PIN_MODE_IN;
    state->level = safe_gpio_get(phys_pin);
#if PICOLAB_HAS_EXT_PULLUP_CTRL
    state->pull_up = gpio_get_out_level(PICOLAB_PULLUP_CTRL_PINS[pin]) == PICOLAB_PULLUP_ENABLE_LEVEL;
#else
    state->pull_up = gpio_is_pulled_up(phys_pin);
#endif
    static const uint8_t drive_ma[] = {2, 4, 8, 12};
    state->drive_ma = drive_ma[gpio_get_drive_strength(phys_pin) & 3];
    state->pwm_duty = pwm_duty_percent[pin];
    uint32_t div16 = pwm_hw->slice[slice].div & 0xFFFu;
    state->pwm_hz = div16 && pwm_slice_period[slice]
        ? (float)clock_get_hz(clk_sys) * 16.0f / ((float)div16 * (float)pwm_slice_period[slice]) : 0.0f;
}

bool core_pin_probe_owned(int pin) { return debug_probe_pin_owned(pin); }
void core_pin_input(int pin) { config_pin_mode(pin, MANAGED_PINS[pin], "in"); }
void core_pin_output(int pin, bool level) { board_write_pin(pin, level); }
void core_pin_pull(int pin, bool pull_up) { config_pin_pull(pin, MANAGED_PINS[pin], pull_up); }
void core_pin_drive(int pin, int drive_ma) { set_gpio_drive_strength(MANAGED_PINS[pin], drive_ma); }

void core_pin_pwm(int pin, uint32_t freq_hz, int duty) {
    if (freq_hz) pwm_set_pin_frequency(pin, freq_hz);
    if (!pwm_pin_active(pin)) config_pin_mode(pin, MANAGED_PINS[pin], "pwm");
    pwm_set_pin_duty(pin, duty);
}

pwm_sharing_t core_pwm_sharing(int pin_a, int pin_b) {
    uint8_t a = MANAGED_PINS[pin_a], b = MANAGED_PINS[pin_b];
    if (pwm_gpio_to_slice_num(a) != pwm_gpio_to_slice_num(b)) return PWM_INDEPENDENT;
    return pwm_gpio_to_channel(a) == pwm_gpio_to_channel(b) ? PWM_SAME_OUTPUT : PWM_SAME_FREQUENCY;
}

uint8_t core_digital_levels(void) { return read_logic_bus_state(); }

uint32_t core_reading_count(void) { return core1_reading_count; }
bool core_analog_available(int channel) { return is_analog_channel_available(channel); }
float core_analog_volts(int channel) { return analog_raw_to_volts(shared_analog[channel]); }
int core_psu_reading(psu_reading_t reading) { return shared_psu_real[reading]; }

void core_power_read(core_power_t *state) {
    state->state_known = psu_adj_state_known;
    state->voltage_known = psu_adj_voltage_known;
    state->current_known = psu_adj_current_known;
    state->enabled = psu_adj_enabled;
    state->millivolts = psu_adj_voltage_mv;
    state->current_limit_ma = psu_adj_current_ma;
}

uint32_t core_i2c_speed(void) { return i2c0_baud_hz; }

void core_i2c_lines(bool *sda_high, bool *scl_high) {
    if (!i2c0_configured) {
        i2c0_apply_config(i2c0_baud_hz);
        sleep_us(20); // The pull-ups need a moment
    }
    *sda_high = gpio_get(PICOLAB_I2C0_SDA_PIN);
    *scl_high = gpio_get(PICOLAB_I2C0_SCL_PIN);
}

static i2c_result_t i2c_result(int ret) {
    if (ret >= 0) return I2C_OK;
    return ret == PICO_ERROR_TIMEOUT ? I2C_TIMEOUT : ret == PICO_ERROR_IO ? I2C_NO_DATA_ACK : I2C_NO_ADDRESS;
}

i2c_result_t core_i2c_scan(uint32_t speed_hz, uint8_t found[I2C_SCAN_MAX_DEVICES], int *count) {
    uint32_t previous = i2c0_baud_hz;
    if (speed_hz) i2c0_apply_config(speed_hz);
    int ret = i2c0_scan(found);
    if (speed_hz) i2c0_apply_config(previous);
    *count = ret < 0 ? 0 : ret;
    return i2c_result(ret);
}

i2c_result_t core_i2c_transfer(uint32_t speed_hz, uint8_t address, const uint8_t *tx, size_t tx_length,
                               uint8_t *rx, size_t rx_length) {
    uint32_t previous = i2c0_baud_hz;
    if (speed_hz) i2c0_apply_config(speed_hz);
    int ret = 0;
    if (tx_length) ret = i2c0_write(address, tx, tx_length, rx_length != 0);
    if (ret >= 0 && rx_length) ret = i2c0_read(address, rx, rx_length);
    if (speed_hz) i2c0_apply_config(previous);
    return i2c_result(ret);
}

uint32_t core_spi_speed(void) { return spi0_baud_hz; }

void core_spi_transfer(uint32_t speed_hz, int mode, int cs_pin, const uint8_t *tx, size_t tx_length,
                       uint8_t *rx_while_sending, uint8_t pad, uint8_t *rx, size_t rx_length) {
    uint32_t previous = spi0_baud_hz;
    if (speed_hz || !spi0_configured) spi0_apply_config(speed_hz ? speed_hz : previous);
    spi_set_format(PICOLAB_SPI_ID, 8, mode & 2 ? SPI_CPOL_1 : SPI_CPOL_0, mode & 1 ? SPI_CPHA_1 : SPI_CPHA_0, SPI_MSB_FIRST);
    spi0_transfer(cs_pin < 0 ? PICOLAB_SPI_DEFAULT_CS_PIN : MANAGED_PINS[cs_pin],
                  tx, tx_length, rx_while_sending, pad, rx, rx_length);
    // The web page expects its own speed and mode 0
    spi_set_format(PICOLAB_SPI_ID, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    if (speed_hz) spi0_apply_config(previous);
}

uint32_t core_uart_baud(void) { return uart_baud_hz; }

bool core_uart_sending(void) {
    return current_post_connection || uart_tx_head != uart_tx_tail ||
           (uart_get_hw(PICOLAB_UART_ID)->fr & UART_UARTFR_BUSY_BITS);
}

bool core_uart_set_baud(uint32_t baud) {
    if (core_uart_sending()) return false;
    uart_apply_config(baud);
    return true;
}

bool core_uart_send(const uint8_t *data, size_t length) {
    unsigned int used = (uart_tx_head + UART_TX_BUF_SIZE - uart_tx_tail) % UART_TX_BUF_SIZE;
    if (current_post_connection || length > UART_TX_BUF_SIZE - 1 - used) return false;
    for (size_t i = 0; i < length; i++) {
        uart_tx_buffer[uart_tx_head] = data[i];
        uart_tx_head = (uart_tx_head + 1) % UART_TX_BUF_SIZE;
    }
    return true;
}

uint32_t core_uart_received(void) { return agent_uart_received; }
uint8_t core_uart_byte(uint32_t position) { return agent_uart_ring[position % AGENT_UART_RING_SIZE]; }

// The last sector is left alone, as the RP2350 boot ROM may use it for a flash size workaround
#define CORE_RECORD_OFFSET (PICO_FLASH_SIZE_BYTES - 2u * FLASH_SECTOR_SIZE)
_Static_assert(CORE_RECORD_SIZE == FLASH_PAGE_SIZE, "The record is one flash page");

const uint8_t *core_record_read(void) {
    uint32_t address = XIP_BASE + CORE_RECORD_OFFSET;
    return address >= (uint32_t)&__flash_binary_end ? (const uint8_t *)address : NULL;
}

static void core_record_program(void *record) {
    flash_range_erase(CORE_RECORD_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(CORE_RECORD_OFFSET, record, CORE_RECORD_SIZE);
}

bool core_record_write(const uint8_t record[CORE_RECORD_SIZE]) {
    static uint8_t copy[CORE_RECORD_SIZE]; // The source must not be in flash
    const uint8_t *stored = core_record_read();
    if (!stored) return false;
    memcpy(copy, record, sizeof(copy));
    if (memcmp(stored, copy, sizeof(copy)) == 0) return true;
    watchdog_update();
    if (flash_safe_execute(core_record_program, copy, 500) != PICO_OK) return false;
    return memcmp(stored, copy, sizeof(copy)) == 0;
}

// Server-Sent Events (SSE) streaming engine for pushing real-time scope/telemetry data

typedef enum { SSE_ALL, SSE_LOGIC_START, SSE_LOGIC_PART, SSE_LOGIC_END } sse_event_t;

static void sse_update_connection_state(void) {
    browser_connection_active = false;
    for (unsigned i = 0; i < SSE_MAX_CLIENTS; i++) {
        if (sse_clients[i].pcb && sse_clients[i].headers_sent) {
            browser_connection_active = true;
            break;
        }
    }
}

static void sse_forget(sse_client_t *client) {
    memset(client, 0, sizeof(*client));
    sse_update_connection_state();
}

static void sse_abort_client(sse_client_t *client) {
    struct tcp_pcb *pcb = client->pcb;
    tcp_arg(pcb, NULL);
    tcp_err(pcb, NULL);
    tcp_recv(pcb, NULL);
    sse_forget(client);
    tcp_abort(pcb);
}

static void sse_err_cb(void *arg, err_t err) {
    (void)err;
    if (arg) sse_forget((sse_client_t *)arg);
}

static err_t sse_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    (void)err;
    sse_client_t *client = (sse_client_t *)arg;
    if (p) {
        uint16_t length = p->tot_len;
        if (!client->requested) {
            uint16_t copied = 0;
            if (length <= SSE_MAX_REQUEST - client->request_length) {
                copied = pbuf_copy_partial(p, client->request + client->request_length, length, 0);
            }
            if (copied != length) {
                pbuf_free(p);
                sse_abort_client(client);
                return ERR_ABRT;
            }
            client->request_length += length;
            client->request[client->request_length] = '\0';
            client->requested = strstr(client->request, "\r\n\r\n") != NULL;
        }
        tcp_recved(tpcb, length);
        pbuf_free(p);
    } else {
        tcp_arg(tpcb, NULL);
        tcp_err(tpcb, NULL);
        tcp_recv(tpcb, NULL);
        sse_forget(client);
        if (tcp_close(tpcb) != ERR_OK) {
            tcp_abort(tpcb);
            return ERR_ABRT;
        }
    }
    return ERR_OK;
}

static err_t sse_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || !newpcb) return err;
    for (unsigned i = 0; i < SSE_MAX_CLIENTS; i++) {
        sse_client_t *client = &sse_clients[i];
        if (!client->pcb) {
            memset(client, 0, sizeof(*client));
            client->pcb = newpcb;
            client->connected_since = to_ms_since_boot(get_absolute_time());
            tcp_nagle_disable(newpcb);
            tcp_arg(newpcb, client);
            tcp_err(newpcb, sse_err_cb);
            tcp_recv(newpcb, sse_recv_cb);
            return ERR_OK;
        }
    }
    tcp_abort(newpcb);
    return ERR_ABRT;
}

// A connection that never sends its request would otherwise hold one of the few slots for good
#define SSE_REQUEST_TIMEOUT_MS 5000

static void sse_send_headers(void) {
    uint32_t now = to_ms_since_boot(get_absolute_time());
    for (unsigned i = 0; i < SSE_MAX_CLIENTS; i++) {
        sse_client_t *client = &sse_clients[i];
        if (!client->pcb || client->headers_sent) continue;
        if (!client->requested) {
            if (now - client->connected_since >= SSE_REQUEST_TIMEOUT_MS) sse_abort_client(client);
            continue;
        }
        if (!http_origin_allowed(client->request, client->request_length, true)) {
            static const char refused[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            struct tcp_pcb *pcb = client->pcb;
            tcp_write(pcb, refused, sizeof(refused) - 1, TCP_WRITE_FLAG_COPY);
            tcp_arg(pcb, NULL);
            tcp_err(pcb, NULL);
            tcp_recv(pcb, NULL);
            sse_forget(client);
            if (tcp_close(pcb) != ERR_OK) tcp_abort(pcb);
            continue;
        }
        // The page is served from another port, so the browser needs its origin named here
        size_t origin_length = 0;
        const char *origin = http_header(client->request, client->request_length, "Origin", &origin_length);
        char headers[256];
        int length = snprintf(headers, sizeof(headers),
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
            "Cache-Control: no-cache\r\nConnection: keep-alive\r\n%s%.*s\r\n\r\n",
            origin ? "Access-Control-Allow-Origin: " : "Vary: Origin",
            (int)(origin ? origin_length : 0), origin ? origin : "");
        if (length <= 0 || length >= (int)sizeof(headers)) {
            sse_abort_client(client);
            continue;
        }
        if (tcp_write(client->pcb, headers, (uint16_t)length, TCP_WRITE_FLAG_COPY) == ERR_OK) {
            client->headers_sent = true;
            client->blocked = false;
            send_sysinfo_pending = true;
            tcp_output(client->pcb);
        }
    }
    sse_update_connection_state();
}

static bool sse_client_eligible(const sse_client_t *client, sse_event_t event) {
    return client->pcb && client->headers_sent &&
        ((event != SSE_LOGIC_PART && event != SSE_LOGIC_END) || client->logic_receiving);
}

// tcp_write needs both buffer space and free queue entries, one per segment plus a spare
static bool sse_has_room(const sse_client_t *client, size_t length) {
    return tcp_sndbuf(client->pcb) >= length &&
        tcp_sndqueuelen(client->pcb) + length / TCP_MSS + 2 <= TCP_SND_QUEUELEN;
}

static bool sse_ready(size_t length, sse_event_t event) {
    bool available = false;
    bool blocked = false;
    uint32_t now = to_ms_since_boot(get_absolute_time());
    for (unsigned i = 0; i < SSE_MAX_CLIENTS; i++) {
        sse_client_t *client = &sse_clients[i];
        if (!sse_client_eligible(client, event)) continue;
        if (client->blocked && sse_has_room(client, client->blocked_length)) client->blocked = false;
        if (!sse_has_room(client, length)) {
            if (!client->blocked) {
                client->blocked = true;
                client->blocked_since = now;
                client->blocked_length = length;
            } else if (length > client->blocked_length) {
                client->blocked_length = length;
            }
            if (now - client->blocked_since >= 2000) {
                sse_abort_client(client);
                continue;
            }
            blocked = true;
        } else {
            available = true;
        }
    }
    return available && !blocked;
}

static bool sse_broadcast(const char *data, size_t length, sse_event_t event) {
    if (length > UINT16_MAX || !sse_ready(length, event)) return false;
    bool sent = false;
    for (unsigned i = 0; i < SSE_MAX_CLIENTS; i++) {
        sse_client_t *client = &sse_clients[i];
        if (!sse_client_eligible(client, event)) continue;
        if (tcp_write(client->pcb, data, (u16_t)length, TCP_WRITE_FLAG_COPY) != ERR_OK) {
            sse_abort_client(client);
            continue;
        }
        if (event == SSE_LOGIC_START) client->logic_receiving = true;
        if (event == SSE_LOGIC_END) client->logic_receiving = false;
        sent = true;
    }
    return sent;
}

// Starts the TCP listener for the live telemetry datastream
void sse_server_init(void) {
    struct tcp_pcb *pcb = tcp_new();
    tcp_bind(pcb, IP_ADDR_ANY, 8080);
    pcb = tcp_listen(pcb);
    tcp_accept(pcb, sse_accept_cb);
}

// Returns how many bytes at the end of data belong to an unfinished UTF-8 character
static int utf8_incomplete_tail(const char *data, int len) {
    for (int n = 1; n <= 3 && n <= len; n++) {
        unsigned char c = (unsigned char)data[len - n];
        if ((c & 0xC0) == 0x80) continue;
        int need = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 1;
        return need > n ? n : 0;
    }
    return 0;
}

// The rest of a split character is awaited this long before the bytes are sent as they are
#define UART_UTF8_WAIT_US 100000

// Pushes buffered incoming hardware UART bytes up to browser UI
static bool handle_sse_uart(void) {
    if (!has_new_uart_data) return false;

    char buf[512];
    int pos = snprintf(buf, sizeof(buf), "event: uart\ndata: {\"text\": \"");
    
    static const char hex_digits[] = "0123456789abcdef";
    int chars_to_process = 0;
    int max_chars = (uart_rx_len > 128) ? 128 : uart_rx_len;
    for (int i = 0; i < max_chars; i++) {
        unsigned char c = (unsigned char)uart_rx_buffer[i];
        int escaped_len = (c < 0x20 && c != '\n' && c != '\r') ? 6 :
                          (c == '\n' || c == '\r' || c == '"' || c == '\\') ? 2 : 1;
        if (pos + escaped_len + 5 > (int)sizeof(buf)) break;

        if (c == '\n') { buf[pos++] = '\\'; buf[pos++] = 'n'; }
        else if (c == '\r') { buf[pos++] = '\\'; buf[pos++] = 'r'; }
        else if (c == '"') { buf[pos++] = '\\'; buf[pos++] = '"'; }
        else if (c == '\\') { buf[pos++] = '\\'; buf[pos++] = '\\'; }
        else if (c < 0x20) {
            buf[pos++] = '\\'; buf[pos++] = 'u';
            buf[pos++] = '0'; buf[pos++] = '0';
            buf[pos++] = hex_digits[c >> 4];
            buf[pos++] = hex_digits[c & 0x0F];
        } else { buf[pos++] = (char)c; }
        chars_to_process++;
    }

    // Each event is decoded on its own, so a character must not be split between two events
    int tail = utf8_incomplete_tail(uart_rx_buffer, chars_to_process);
    if (tail && (chars_to_process < uart_rx_len || time_us_32() - uart_rx_last_us < UART_UTF8_WAIT_US)) {
        chars_to_process -= tail;
        pos -= tail; // these bytes are never escaped
        if (chars_to_process == 0) return false;
    }
    snprintf(buf + pos, sizeof(buf) - (size_t)pos, "\"}\n\n");

    if (sse_broadcast(buf, strlen(buf), SSE_ALL)) {
        int remaining = uart_rx_len - chars_to_process;
        if (remaining > 0) {
            memmove(uart_rx_buffer, uart_rx_buffer + chars_to_process, (size_t)remaining);
            uart_rx_len = remaining;
        } else {
            has_new_uart_data = false;
            uart_rx_len = 0;
        }
        return true;
    }
    return false;
}

// Sends complete system health/stats JSON over SSE event stream
static bool handle_sse_sysinfo(void) {
    if (!send_sysinfo_pending) return false;

#ifndef SYSINFO_BASE
#define SYSINFO_BASE 0x40000000
#endif
    uint32_t chip_id = *(volatile uint32_t *)(SYSINFO_BASE);
    uint8_t chip_rev = (chip_id >> 28) & 0xF;
    const char* chip_name = "Unknown";
    uint32_t flash_used_bytes = (uint32_t)(&__flash_binary_end - &__flash_binary_start);
    float flash_used_mb = (float)flash_used_bytes / (1024.0f * 1024.0f);

    // Call our new system RAM functions
    uint32_t total_ram_kb = get_total_ram() / 1024;
    float used_ram_kb = (float)get_used_ram() / 1024.0f;
    
#if defined(PICO_RP2350)
    uint32_t pkg = *(volatile uint32_t *)(SYSINFO_BASE + 4);
    chip_name = ((pkg & 1) == 0) ? "RP2350B" : "RP2350A";
#elif defined(PICO_RP2040)
    chip_name = "RP2040";
#else
    chip_name = "RP-Unknown";
#endif

    char buf[640];
    int len = snprintf(buf, sizeof(buf), 
        "event: sysinfo\n"
        "data: {\"fw\":\"Version %s\",\"board\":\"%s\",\"chip\":\"%s\",\"rev\":%d,\"serial\":\"%s\",\"flash\":%lu,\"flash_used\":%.2f,\"ram\":%lu,\"ram_used\":%.f,\"clk\":%lu,\"adc_fs\":%.1f,\"adc_ch\":%d,\"has_adj\":%d,\"power_known\":%d,\"power_enabled\":%d,\"power_mv_known\":%d,\"power_ma_known\":%d,\"power_mv\":%u,\"power_ma\":%u,\"ip\":\"%s\"}\n\n",
        PICOLAB_FIRMWARE_VERSION, PICOLAB_BOARD_NAME, chip_name, chip_rev, global_serial_str,
        global_flash_mb, flash_used_mb, total_ram_kb, used_ram_kb, clock_get_hz(clk_sys) / 1000000,
        PICOLAB_ADC_FULL_SCALE_V, PICOLAB_ADC_ACTIVE_CHANNELS, PICOLAB_HAS_ADJ_RAIL ? 1 : 0, psu_adj_state_known ? 1 : 0,
        psu_adj_enabled ? 1 : 0, psu_adj_voltage_known ? 1 : 0, psu_adj_current_known ? 1 : 0,
        (unsigned)psu_adj_voltage_mv, (unsigned)psu_adj_current_ma,
        ip4addr_ntoa(&ipaddr));

    if (len > 0 && len < (int)sizeof(buf) && sse_broadcast(buf, (size_t)len, SSE_ALL)) {
        send_sysinfo_pending = false;
        return true;
    }

    return false;
}

static bool handle_sse_resources(uint32_t now) {
    static uint32_t last_sent;
    if (now - last_sent < 1000) return false;
    char buf[192];
    agent_summary_t agents = agent_watch_summary();
    int len = snprintf(buf, sizeof(buf),
        "event: resources\ndata: {\"heap_free\":%lu,\"loop_pct\":%lu,\"capturing\":%d,"
        "\"agents\":{\"changes\":%lu,\"outputs\":%lu,\"stopped\":%d,\"idle_s\":%ld}}\n\n",
        (unsigned long)get_free_heap_estimate(), (unsigned long)loop_stage_percent,
        scope_running || logic_running, (unsigned long)agents.changes, (unsigned long)agents.outputs, agents.stopped, agents.idle_s);
    if (len <= 0 || len >= (int)sizeof(buf) || !sse_broadcast(buf, (size_t)len, SSE_ALL)) return false;
    last_sent = now;
    return true;
}

// Transmits real-time GPIO and PSU states to sync the web UI indicators
static bool handle_sse_gpio(void) {
    psu_refresh_telemetry();
    char buf[128];
    int pos = snprintf(buf, sizeof(buf), "data: %04X%04X%04X%04X%04X%04X%04X%04X%04X\n\n", 
                    shared_analog[0], shared_analog[1], shared_analog[2], shared_analog[3],
                    shared_psu_mock[0], shared_psu_mock[1], shared_psu_mock[2], shared_psu_mock[3],
                    shared_digital);

    return pos > 0 && pos < (int)sizeof(buf) && sse_broadcast(buf, (size_t)pos, SSE_ALL);
}

// Formats binary oscilloscope capture data into Base64 and pushes via SSE
static bool handle_sse_scope(void) {
    // After a settings change the capture no longer matches them; core 1 is about to replace it
    if (!scope_data_ready || scope_rearm_requested) return false;

    // Skip the costly encoding while the TCP send buffer cannot hold the frame anyway
    if (!sse_ready((((size_t)scope_current_samples * 2 + 2) / 3) * 4 + 100, SSE_ALL)) return false;

    static char b64_buf[((MAX_SCOPE_SAMPLES * 2) * 4 / 3) + 4]; 
    static char sse_out_buf[((MAX_SCOPE_SAMPLES * 2) * 4 / 3) + 100]; 

    base64_encode((uint8_t*)scope_buffer, (size_t)(scope_current_samples * 2), b64_buf);

    int total_len = snprintf(sse_out_buf, sizeof(sse_out_buf), 
        "event: scope\ndata: {\"ch\":%d,\"tb\":%g,\"mask\":%d,\"data\":\"%s\"}\n\n",
        scope_trig_ch, (double)scope_timebase_ms, scope_active_mask, b64_buf);

    if (total_len > 0 && total_len < (int)sizeof(sse_out_buf)) {
        if (sse_broadcast(sse_out_buf, (size_t)total_len, SSE_ALL)) {
            // Core 1 resumes as soon as scope_data_ready is cleared, so it has to come last
            scope_triggered = false;
            if (scope_mode == 1) scope_running = false;
            __dmb();
            scope_data_ready = false;
            return true;
        }
    }
    return false;
}

// Queues async I2C/SPI transactions results back to the browser
static bool handle_sse_bus(void) {
    if (!bus_event_count) return false;

    char evt_buf[768];
    int len = snprintf(evt_buf, sizeof(evt_buf), "event: bus\ndata: %s\n\n", bus_event_payload[bus_event_tail]);
    if (len <= 0 || len >= (int)sizeof(evt_buf)) {
        bus_event_tail = (bus_event_tail + 1) % BUS_EVENT_QUEUE_SIZE;
        bus_event_count--;
        return false;
    }

    if (sse_broadcast(evt_buf, (size_t)len, SSE_ALL)) {
        bus_event_tail = (bus_event_tail + 1) % BUS_EVENT_QUEUE_SIZE;
        bus_event_count--;
        return true;
    }
    return false;
}

// Run-Length Encodes captured samples into byte pairs [value, count], continuing at *position,
// until the output is full. Encoding chunk by chunk needs no buffer for the whole result, which
// can be twice the size of the capture when the signals change on every sample.
static size_t rle_encode_chunk(const volatile uint8_t *samples, size_t sample_count, size_t *position,
                               uint8_t *out, size_t out_size) {
    size_t in = *position;
    size_t length = 0;
    while (in < sample_count && length + 2 <= out_size) {
        uint8_t value = samples[in++];
        uint8_t count = 1;
        while (in < sample_count && count < 255 && samples[in] == value) {
            in++;
            count++;
        }
        out[length++] = value;
        out[length++] = count;
    }
    *position = in;
    return length;
}

// Processes the large logic analyzer buffer over SSE by chunking it to avoid memory exhaustion
static bool handle_sse_logic(void) {
    static size_t send_position = 0;
    static uint32_t last_chunk_time = 0;
    static uint32_t send_generation = 0;
    static char b64_buf[516]; 
    static char sse_buf[600]; 
    
    // The browser joins the base64 chunks, so full chunks must be a multiple of 3 bytes
    static uint8_t rle_buf[384];

    if (!logic_data_ready) {
        logic_send_state = 0;
        return false;
    }
    if (logic_send_state != 0) {
        bool receiving = false;
        for (unsigned i = 0; i < SSE_MAX_CLIENTS; i++) {
            if (sse_client_eligible(&sse_clients[i], SSE_LOGIC_PART)) receiving = true;
        }
        if (!receiving) {
            logic_send_state = 0;
            logic_data_ready = false;
            return false;
        }
    }

    uint32_t now = to_ms_since_boot(get_absolute_time());
    if (now - last_chunk_time < 5) {
        return false;
    }

    if (logic_send_state == 0) {
        const char* start_evt = "event: logic_start\ndata: {}\n\n";
        if (sse_ready(strlen(start_evt), SSE_LOGIC_START)) {
            send_generation = logic_generation;
            if (sse_broadcast(start_evt, strlen(start_evt), SSE_LOGIC_START)) {
                logic_send_state = 1;
                send_position = 0;
                last_chunk_time = now;
                return true; 
            }
        }
        return false;
    }

    if (logic_send_state == 1) {
        if (sse_ready(sizeof(rle_buf) / 3 * 4 + 30, SSE_LOGIC_PART)) {
            size_t position = send_position;
            size_t chunk_size = rle_encode_chunk(logic_buffer, MAX_LOGIC_SAMPLES, &position, rle_buf, sizeof(rle_buf));
            base64_encode(rle_buf, chunk_size, b64_buf);
            int len = snprintf(sse_buf, sizeof(sse_buf), "event: logic_data\ndata: %s\n\n", b64_buf);

            if (len > 0 && len < (int)sizeof(sse_buf) && sse_broadcast(sse_buf, (size_t)len, SSE_LOGIC_PART)) {
                send_position = position;
                last_chunk_time = now;
                if (send_position >= MAX_LOGIC_SAMPLES) logic_send_state = 2;
                return true;
            }
        }
        return false;
    }

    if (logic_send_state == 2) {
        char end_evt[128];
        int len = snprintf(end_evt, sizeof(end_evt), "event: logic_end\ndata: {\"rate\":%.0f,\"generation\":%u}\n\n", (double)logic_sample_rate_hz, send_generation);
        if (len > 0 && len < (int)sizeof(end_evt)) {
            if (sse_broadcast(end_evt, (size_t)len, SSE_LOGIC_END)) {
                logic_send_state = 0;
                logic_data_ready = false; 
                last_chunk_time = now;
                return true;
            }
        }
    }

    return false;
}

// Telemetry poll loop for organizing SSE data streams
void sse_telemetry_task(void) {
    static uint32_t last_gpio_time = 0;
    uint32_t now = to_ms_since_boot(get_absolute_time());
    hw_uart_rx_task();
    sse_send_headers();

    if (browser_connection_active) {
        bool output_needed = false;
        output_needed |= handle_sse_uart();
        output_needed |= handle_sse_sysinfo();
        output_needed |= handle_sse_bus();

        // Pause non-critical updates during heavy logic or scope streams to avoid buffer starves
        if (!logic_data_ready && !scope_data_ready) {
            output_needed |= handle_sse_resources(now);

            if (now - last_gpio_time >= 10) {
                last_gpio_time = now;
                output_needed |= handle_sse_gpio();
            }
        }

        output_needed |= handle_sse_scope();
        output_needed |= handle_sse_logic();

        if (output_needed) {
            for (unsigned i = 0; i < SSE_MAX_CLIENTS; i++) {
                if (sse_clients[i].pcb && sse_clients[i].headers_sent) tcp_output(sse_clients[i].pcb);
            }
        }
    }
}

// HTTP POST handlers for sending data out over physical UART
void uart_tx_task(void) {
    hw_uart_tx_task();
}

// Intercepts and configures HTTP POST request aimed at the UART interface
err_t httpd_post_begin(void *connection, const char *uri, const char *http_request,
                       u16_t http_request_len, int content_len, char *response_uri,
                       u16_t response_uri_len, u8_t *post_auto_wnd) {
    if (agent_http_owns(uri)) {
        return agent_http_post_begin(connection, uri, http_request, http_request_len, content_len,
                                     response_uri, response_uri_len, post_auto_wnd);
    }
    if (strcmp(uri, "/uart_tx") == 0) {
        if (!http_origin_allowed(http_request, http_request_len, false)) {
            snprintf(response_uri, response_uri_len, "/forbidden.json");
            return ERR_VAL;
        }
        if (content_len < 0 || content_len > UART_TX_BUF_SIZE - 1) {
            snprintf(response_uri, response_uri_len, "/uart-too-large.json");
            return ERR_VAL;
        }
        unsigned int used = (uart_tx_head + UART_TX_BUF_SIZE - uart_tx_tail) % UART_TX_BUF_SIZE;
        if (current_post_connection || (unsigned int)content_len > UART_TX_BUF_SIZE - 1 - used) {
            snprintf(response_uri, response_uri_len, "/uart-busy.json");
            return ERR_VAL;
        }
        current_post_connection = connection;
        uart_post_remaining = content_len;
        uart_post_failed = false;
        snprintf(response_uri, response_uri_len, "/ok.json");
        return ERR_OK;
    }
    return ERR_VAL; 
}

// Copies chunks of the HTTP POST body directly into the UART transmit ring buffer
err_t httpd_post_receive_data(void *connection, struct pbuf *p) {
    if (agent_http_post_active(connection)) return agent_http_post_receive(connection, p);
    if (connection == current_post_connection && p != NULL) {
        unsigned int used = (uart_tx_head + UART_TX_BUF_SIZE - uart_tx_tail) % UART_TX_BUF_SIZE;
        if (p->tot_len > uart_post_remaining || p->tot_len > UART_TX_BUF_SIZE - 1 - used) {
            uart_post_failed = true;
            pbuf_free(p);
            return ERR_VAL;
        }
        for (struct pbuf *part = p; part != NULL; part = part->next) {
            for (uint16_t i = 0; i < part->len; i++) {
                uart_tx_buffer[uart_tx_head] = ((uint8_t *)part->payload)[i];
                uart_tx_head = (uart_tx_head + 1) % UART_TX_BUF_SIZE;
            }
        }
        uart_post_remaining -= p->tot_len;
        pbuf_free(p); 
        return ERR_OK;
    }
    if (p != NULL) pbuf_free(p);
    return ERR_VAL;
}

// Cleanup after HTTP POST finishes
void httpd_post_finished(void *connection, char *response_uri, u16_t response_uri_len) {
    if (agent_http_post_active(connection)) {
        agent_http_post_finished(connection, response_uri, response_uri_len);
        return;
    }
    if (connection == current_post_connection) {
        current_post_connection = NULL;
        snprintf(response_uri, response_uri_len, "%s",
                 uart_post_failed || uart_post_remaining != 0 ? "/uart-error.json" : "/ok.json");
    }
}

// Handles deferred bootloader jumps or full system resets. The main loop keeps running for a
// moment first, so that the HTTP reply is delivered and the status LED changes.
#define REBOOT_DELAY_MS 250
static void process_pending_reboots(void) {
    static bool waiting = false;
    static uint32_t requested_at = 0;
    if (!reboot_to_bootsel_pending && !reboot_normal_pending) return;

    uint32_t now = to_ms_since_boot(get_absolute_time());
    if (!waiting) {
        waiting = true;
        requested_at = now;
    }
    if (now - requested_at < REBOOT_DELAY_MS) return;

    if (reboot_to_bootsel_pending) {
        watchdog_hw->scratch[4] = 0; // Marks watchdog timeouts, and would outlast flashing
        reset_usb_boot(0, 0);
    }
    // Unlike a watchdog timeout, this is not reported as an unexpected reset after the restart
    watchdog_reboot(0, 0, 1);
    while (1) tight_loop_contents();
}

// Feeds the watchdog as long as both cores are alive. Core 1 gets 2 s before feeding stops.
static void watchdog_service(void) {
    static uint32_t last_heartbeat = 0;
    static uint32_t last_change = 0;
    uint32_t now = to_ms_since_boot(get_absolute_time());
    uint32_t heartbeat = core1_heartbeat;
    if (heartbeat != last_heartbeat || last_change == 0) {
        last_heartbeat = heartbeat;
        last_change = now;
    }
    if (now - last_change < 2000) watchdog_update();
}

// Performs initial hardware GPIO states setup depending on the exact board configuration
static void board_runtime_init(void) {
#if PICOLAB_HAS_EXT_DIR_CTRL
    for (int i = 0; i < NUM_MANAGED_PINS; i++) {
        uint8_t ctrl_pin = PICOLAB_DIR_CTRL_PINS[i];
        if (ctrl_pin == PICOLAB_UNUSED_PIN) continue;
        gpio_init(ctrl_pin);
        gpio_set_dir(ctrl_pin, GPIO_OUT);
        gpio_put(ctrl_pin, !PICOLAB_DIR_OUT_LEVEL);
    }
#endif

#if PICOLAB_HAS_EXT_PULLUP_CTRL
    for (int i = 0; i < NUM_MANAGED_PINS; i++) {
        uint8_t ctrl_pin = PICOLAB_PULLUP_CTRL_PINS[i];
        if (ctrl_pin == PICOLAB_UNUSED_PIN) continue;
        gpio_init(ctrl_pin);
        gpio_set_dir(ctrl_pin, GPIO_OUT);
        gpio_put(ctrl_pin, !PICOLAB_PULLUP_ENABLE_LEVEL);
    }
#endif

    for (int i = 0; i < NUM_MANAGED_PINS; i++) {
        uint8_t pin = MANAGED_PINS[i];
        gpio_init(pin);
        board_set_pin_direction(i, false);
        board_set_pin_pull(i, false);
    }

#if PICOLAB_HAS_ADJ_RAIL
    if (rail_safe_startup()) psu_adj_state_known = rail_hw_enable(psu_adj_enabled);
    else psu_adj_state_known = false;
    psu_adj_voltage_known = psu_adj_current_known = psu_adj_state_known;
#endif

#if PICOLAB_HAS_BOOTSEL_BUTTON
    gpio_init(PICOLAB_BOOTSEL_BUTTON_PIN);
    gpio_set_dir(PICOLAB_BOOTSEL_BUTTON_PIN, GPIO_IN);
    gpio_pull_up(PICOLAB_BOOTSEL_BUTTON_PIN);
#endif

#if PICOLAB_HAS_NEOPIXEL
    if (!status_led_init()) panic("Failed to initialize PicoLab status LED");
    (void)colored_status_led_set_on_with_color(PICO_COLORED_STATUS_LED_COLOR_FROM_RGB(0, 0, 0));
#endif
}

// Background task verifying if BOOTSEL button was held long enough to trigger bootloader restart
static void board_bootsel_button_task(void) {
#if PICOLAB_HAS_BOOTSEL_BUTTON
    static uint32_t pressed_since = 0;
    bool active = gpio_get(PICOLAB_BOOTSEL_BUTTON_PIN) == PICOLAB_BOOTSEL_BUTTON_ACTIVE_LEVEL;
    uint32_t now = to_ms_since_boot(get_absolute_time());

    if (active) {
        if (pressed_since == 0) pressed_since = now;
        if ((now - pressed_since) > 800) {
            reboot_to_bootsel_pending = true;
            pressed_since = now;
        }
    } else {
        pressed_since = 0;
    }
#endif
}

// Main routine (Core 0)
int main(void) {
    // Elevate the system clock; the default 1.10 V core voltage is enough up to 200 MHz
#if PICOLAB_SYS_CLOCK_KHZ > 200000
    vreg_set_voltage(VREG_VOLTAGE_1_00 + (PICOLAB_VREG_MV - 1000) / 50);
    sleep_ms(10);
#else
    // The regulator keeps its setting across a debugger reset, so restore the default explicitly
    vreg_set_voltage(VREG_VOLTAGE_DEFAULT);
#endif
    set_sys_clock_khz(PICOLAB_SYS_CLOCK_KHZ, true);
    detect_flash_size();

    // Prepare fundamental board API & initialize communication UARTs
    board_init();
    hw_uart_bridge_init();

    // Retrieve unique pico ID to assign distinct serial numbers
    pico_get_unique_board_id_string(global_serial_str, sizeof(global_serial_str));
    send_sysinfo_pending = true;

    board_runtime_init();
    debug_probe_init();
    
    // TinyUSB setup for virtual USB Ethernet functionality
    tusb_rhport_init_t dev_init = { .role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO };
    tusb_init(BOARD_TUD_RHPORT, &dev_init);
    // Drop off the bus briefly so the host re-enumerates after a warm reset (e.g. SWD flashing)
    tud_disconnect();
    sleep_ms(300);
    tud_connect();
    board_init_after_tusb();
    
    // Boot up Lightweight IP stack (lwIP) + HTTP Server + DNS/DHCP
    init_lwip();
    while (!netif_is_up(&netif_data));
    while (dhserv_init(&dhcp_config) != ERR_OK);
    while (dnserv_init(IP_ADDR_ANY, 53, dns_query_proc) != ERR_OK);
    
    agent_http_init();
    httpd_init();
    http_set_cgi_handlers(cgi_handlers, LWIP_ARRAYSIZE(cgi_handlers));
    sse_server_init(); 
    
    critical_section_init(&logic_lock);

    // Core 1 launched once network initialization completes. Reset it first, as it can still
    // be running the previous image after a debugger reset.
    multicore_reset_core1();
    multicore_launch_core1(core1_entry);

    // Reboot if a core stops servicing its loop (e.g. after a fatal USB error)
    last_reset_by_watchdog = watchdog_caused_reboot() && watchdog_enable_caused_reboot();
    watchdog_enable(3000, true);

    // Primary Core 0 Loop (Networking, CLI, Logging & System Admin)
    uint32_t loop_sample_start = time_us_32();
    while (1) {
        uint32_t loop_elapsed = time_us_32() - loop_sample_start;
        if (loop_elapsed >= 1000000) {
            loop_stage_percent = loop_stage_us >= loop_elapsed ? 100 :
                (uint32_t)(((uint64_t)loop_stage_us * 100) / loop_elapsed);
            loop_stage_us = 0;
            loop_sample_start = time_us_32();
        }
        watchdog_service();
        RUN_STAGE(STAGE_USB, tud_task());
        RUN_STAGE(STAGE_PROBE, debug_probe_task());
        RUN_STAGE(STAGE_LWIP, sys_check_timeouts());
        RUN_STAGE(STAGE_CLI, cli_usb_task());
        RUN_STAGE(STAGE_LED, led_blinking_task());
        RUN_STAGE(STAGE_SSE, sse_telemetry_task());
        RUN_STAGE(STAGE_UART, uart_tx_task());
        automation_lease_task();
        RUN_STAGE(STAGE_AGENT, agent_http_task());
        RUN_STAGE(STAGE_BUTTON, board_bootsel_button_task());
        RUN_STAGE(STAGE_NETTX, usb_network_flush_tx());
        process_pending_reboots();
    }
}

// TinyUSB runtime suspension callbacks modifying status LED blink rates
void tud_mount_cb(void) { debug_probe_disconnect(); blink_interval_ms = BLINK_MOUNTED; }
void tud_umount_cb(void) { debug_probe_disconnect(); usb_network_drop_tx(); blink_interval_ms = BLINK_NOT_MOUNTED; }
void tud_suspend_cb(bool remote_wakeup_en) { (void)remote_wakeup_en; blink_interval_ms = BLINK_SUSPENDED; }
void tud_resume_cb(void) { blink_interval_ms = tud_mounted() ? BLINK_MOUNTED : BLINK_NOT_MOUNTED; }

// Required architectural LWIP stubs ensuring compatibilities 
sys_prot_t sys_arch_protect(void) { return 0; }
void sys_arch_unprotect(sys_prot_t pval) { (void)pval; }
uint32_t sys_now(void) { return to_ms_since_boot(get_absolute_time()); }