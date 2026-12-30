#ifndef PICOLAB_DAP_CONFIG_H
#define PICOLAB_DAP_CONFIG_H

#include <string.h>
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "cmsis_compiler.h"
#include "board_config.h"
#include "debug_probe.h"

#define CPU_CLOCK clock_get_hz(clk_sys)
#define IO_PORT_WRITE_CYCLES 2U
#define DAP_SWD 1
#define DAP_JTAG 0
#define DAP_DEFAULT_PORT 1U
#define DAP_DEFAULT_SWJ_CLOCK 1000000U
// Bounds how long a WAIT response can block the USB/network loop on core 0.
#define DAP_MAX_TRANSFER_RETRY 100U
// The same for value match reads and for SWJ_Pins waits. The watchdog expires after 3 s.
#define DAP_MAX_MATCH_RETRY 300U
#define DAP_MAX_SWJ_PINS_WAIT_US 1000000U
#define DAP_PACKET_SIZE 64U
#define DAP_PACKET_COUNT 1U
#define DAP_FW_V1
#define SWO_UART 0
#define SWO_MANCHESTER 0
#define SWO_STREAM 0
#define TIMESTAMP_CLOCK 1000000U
#define TARGET_DEVICE_FIXED 0

#define SWCLK_PIN PICOLAB_MANAGED_PINS[DEBUG_PROBE_SWCLK_INDEX]
#define SWDIO_PIN PICOLAB_MANAGED_PINS[DEBUG_PROBE_SWDIO_INDEX]

__STATIC_INLINE uint8_t DAP_GetVendorString(char *str) {
    memcpy(str, "PicoLab", sizeof("PicoLab"));
    return sizeof("PicoLab");
}
__STATIC_INLINE uint8_t DAP_GetProductString(char *str) {
    memcpy(str, "PicoLab CMSIS-DAP", sizeof("PicoLab CMSIS-DAP"));
    return sizeof("PicoLab CMSIS-DAP");
}
__STATIC_INLINE uint8_t DAP_GetSerNumString(char *str) { (void)str; return 0; }
__STATIC_INLINE void PORT_SWD_SETUP(void) { debug_probe_port_on(); }
__STATIC_INLINE void PORT_OFF(void) { debug_probe_port_off(); }
__STATIC_FORCEINLINE uint32_t PIN_SWCLK_TCK_IN(void) { return gpio_get(SWCLK_PIN); }
__STATIC_FORCEINLINE void PIN_SWCLK_TCK_SET(void) { gpio_put(SWCLK_PIN, 1); }
__STATIC_FORCEINLINE void PIN_SWCLK_TCK_CLR(void) { gpio_put(SWCLK_PIN, 0); }
__STATIC_FORCEINLINE uint32_t PIN_SWDIO_TMS_IN(void) { return gpio_get(SWDIO_PIN); }
__STATIC_FORCEINLINE void PIN_SWDIO_TMS_SET(void) { gpio_put(SWDIO_PIN, 1); }
__STATIC_FORCEINLINE void PIN_SWDIO_TMS_CLR(void) { gpio_put(SWDIO_PIN, 0); }
__STATIC_FORCEINLINE uint32_t PIN_SWDIO_IN(void) { return gpio_get(SWDIO_PIN); }
__STATIC_FORCEINLINE void PIN_SWDIO_OUT(uint32_t bit) { gpio_put(SWDIO_PIN, bit & 1u); }
__STATIC_FORCEINLINE void PIN_SWDIO_OUT_ENABLE(void) { debug_probe_swdio_direction(true); }
__STATIC_FORCEINLINE void PIN_SWDIO_OUT_DISABLE(void) { debug_probe_swdio_direction(false); }
__STATIC_FORCEINLINE uint32_t PIN_TDI_IN(void) { return 0; }
__STATIC_FORCEINLINE void PIN_TDI_OUT(uint32_t bit) { (void)bit; }
__STATIC_FORCEINLINE uint32_t PIN_TDO_IN(void) { return 0; }
__STATIC_FORCEINLINE uint32_t PIN_nTRST_IN(void) { return 1; }
__STATIC_FORCEINLINE void PIN_nTRST_OUT(uint32_t bit) { (void)bit; }
__STATIC_FORCEINLINE uint32_t PIN_nRESET_IN(void) { return 1; }
__STATIC_FORCEINLINE void PIN_nRESET_OUT(uint32_t bit) { (void)bit; }
__STATIC_INLINE void LED_CONNECTED_OUT(uint32_t bit) { (void)bit; }
__STATIC_INLINE void LED_RUNNING_OUT(uint32_t bit) { (void)bit; }
__STATIC_INLINE uint32_t TIMESTAMP_GET(void) { return time_us_32(); }
__STATIC_INLINE void DAP_SETUP(void) {}
__STATIC_INLINE uint8_t RESET_TARGET(void) { return 0; }

#endif
