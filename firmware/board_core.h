#ifndef PICOLAB_BOARD_CORE_H
#define PICOLAB_BOARD_CORE_H

// The hardware functions of main.c that the agent API builds on. Tests replace them with fakes.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board_config.h"

#define UART_MIN_BAUD_HZ 300u
#define UART_MAX_BAUD_HZ 6000000u
// Below 5 kHz the clock dividers run out and a full transfer can outlast the watchdog
#define I2C_MIN_BAUD_HZ 5000u
#define I2C_MAX_BAUD_HZ 1000000u
#define SPI_MIN_BAUD_HZ 5000u
#define SPI_MAX_BAUD_HZ 10000000u
#define I2C_SCAN_MAX_DEVICES (0x78 - 0x08)

// Same bit order as AUTOMATION_PORTS in html/automation.js
enum { PORT_UART = 1, PORT_I2C = 2, PORT_SPI = 4, PORT_GPIO = 8, PORT_POWER = 16 };

typedef struct {
    char serial[17];
    const char *version;
    const char *chip;
    uint32_t uptime_s;
    uint32_t clock_mhz;
} core_info_t;
void core_info(core_info_t *info);
uint32_t core_now_ms(void);

// Interfaces reserved by a script in a browser, as PORT_ bits
uint32_t core_reserved_ports(void);
// Scope or logic analyzer runs use the ADC, so analog and power readings stand still
bool core_capture_running(void);

// Pins, index 0 = D1
typedef enum { PIN_MODE_IN, PIN_MODE_OUT, PIN_MODE_PWM } pin_mode_t;
typedef struct {
    pin_mode_t mode;
    bool level;
    bool pull_up;
    int drive_ma;
    int pwm_duty;
    float pwm_hz;
} core_pin_t;
void core_pin_read(int pin, core_pin_t *state);
bool core_pin_probe_owned(int pin);
void core_pin_input(int pin);
void core_pin_output(int pin, bool level);
uint32_t core_pwm_min_hz(void);
void core_pin_pwm(int pin, uint32_t freq_hz, int duty); // freq_hz 0 keeps the frequency
void core_pin_pull(int pin, bool pull_up);
void core_pin_drive(int pin, int drive_ma);
// Two pins on one PWM slice share the frequency, on one channel also the duty
typedef enum { PWM_INDEPENDENT, PWM_SAME_FREQUENCY, PWM_SAME_OUTPUT } pwm_sharing_t;
pwm_sharing_t core_pwm_sharing(int pin_a, int pin_b);
uint8_t core_digital_levels(void);

// Analog and power readings. The count changes with each new set.
typedef enum { PSU_5V_MA, PSU_3V3_MA, PSU_ADJ_MA, PSU_ADJ_MV } psu_reading_t;
uint32_t core_reading_count(void);
bool core_analog_available(int channel);
float core_analog_volts(int channel);
int core_psu_reading(psu_reading_t reading);

// Adjustable rail
typedef struct {
    bool state_known, voltage_known, current_known;
    bool enabled;
    int millivolts;
    int current_limit_ma;
} core_power_t;
void core_power_read(core_power_t *state);
bool psu_adj_voltage_valid(float volts);
bool psu_adj_current_valid(unsigned int milliamps);
bool psu_set_adj_voltage(float volts);
bool psu_set_adj_current(unsigned int milliamps);
bool psu_set_rail_state(const char *output, bool enabled);

// Buses. A speed of 0 keeps the current one; others apply to this transfer only.
typedef enum { I2C_OK = 0, I2C_NO_ADDRESS = -1, I2C_TIMEOUT = -2, I2C_NO_DATA_ACK = -3 } i2c_result_t;
uint32_t core_i2c_speed(void);
void core_i2c_lines(bool *sda_high, bool *scl_high);
i2c_result_t core_i2c_scan(uint32_t speed_hz, uint8_t found[I2C_SCAN_MAX_DEVICES], int *count);
i2c_result_t core_i2c_transfer(uint32_t speed_hz, uint8_t address, const uint8_t *tx, size_t tx_length,
                               uint8_t *rx, size_t rx_length);
uint32_t core_spi_speed(void);
// rx_while_sending may be NULL. cs_pin is a D pin index, or -1 for the CS pin.
void core_spi_transfer(uint32_t speed_hz, int mode, int cs_pin, const uint8_t *tx, size_t tx_length,
                       uint8_t *rx_while_sending, uint8_t pad, uint8_t *rx, size_t rx_length);

// UART. Received bytes are kept here as well as for the browser; the oldest are dropped first.
#if PICO_RP2040
#define AGENT_UART_RING_SIZE 1024u
#else
#define AGENT_UART_RING_SIZE 4096u
#endif
uint32_t core_uart_baud(void);
bool core_uart_set_baud(uint32_t baud);              // false while data is being sent
bool core_uart_send(const uint8_t *data, size_t length); // false when the buffer has no room
bool core_uart_sending(void);
// Counts all bytes ever received; core_uart_byte() works for the last AGENT_UART_RING_SIZE of them
uint32_t core_uart_received(void);
uint8_t core_uart_byte(uint32_t position);

// One small record in flash. NULL if there is no room for it behind the program.
#define CORE_RECORD_SIZE 256u
const uint8_t *core_record_read(void);
bool core_record_write(const uint8_t record[CORE_RECORD_SIZE]);

// Checks shared by the web server callbacks
const char *http_header(const char *headers, size_t length, const char *name, size_t *value_length);
bool http_same_origin(const char *headers, size_t length); // Host and Origin only
bool http_origin_allowed(const char *headers, size_t length, bool event_stream);

#endif
