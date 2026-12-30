#include <string.h>

#include "hardware/gpio.h"
#include "tusb.h"
#include "DAP_config.h"
#include "DAP.h"
#include "debug_probe.h"

static bool probe_active;
static bool response_pending;
static uint8_t response[DAP_PACKET_SIZE];
static debug_probe_stats_t stats;

// Orders the level shifter and GPIO changes so they never drive the line at once.
static void set_direction(unsigned index, bool output) {
#if PICOLAB_HAS_EXT_DIR_CTRL
    if (output) {
        gpio_put(PICOLAB_DIR_CTRL_PINS[index], PICOLAB_DIR_OUT_LEVEL);
        gpio_set_dir(PICOLAB_MANAGED_PINS[index], true);
    } else {
        gpio_set_dir(PICOLAB_MANAGED_PINS[index], false);
        gpio_put(PICOLAB_DIR_CTRL_PINS[index], !PICOLAB_DIR_OUT_LEVEL);
    }
#else
    gpio_set_dir(PICOLAB_MANAGED_PINS[index], output);
#endif
}

void debug_probe_swdio_direction(bool output) {
    set_direction(DEBUG_PROBE_SWDIO_INDEX, output);
}

void debug_probe_port_on(void) {
    if (probe_active) return;
    probe_active = true;
    const unsigned pins[] = { DEBUG_PROBE_SWCLK_INDEX, DEBUG_PROBE_SWDIO_INDEX };
    for (unsigned i = 0; i < 2; ++i) {
        unsigned index = pins[i];
        set_direction(index, false);
#if PICOLAB_HAS_EXT_PULLUP_CTRL
        gpio_put(PICOLAB_PULLUP_CTRL_PINS[index], !PICOLAB_PULLUP_ENABLE_LEVEL);
#endif
        gpio_init(PICOLAB_MANAGED_PINS[index]);
        gpio_put(PICOLAB_MANAGED_PINS[index], 1);
        set_direction(index, true);
    }
}

void debug_probe_port_off(void) {
    if (!probe_active) return;
    set_direction(DEBUG_PROBE_SWCLK_INDEX, false);
    set_direction(DEBUG_PROBE_SWDIO_INDEX, false);
    probe_active = false;
}

bool debug_probe_pin_owned(int pin_index) {
    return probe_active &&
           (pin_index == DEBUG_PROBE_SWCLK_INDEX || pin_index == DEBUG_PROBE_SWDIO_INDEX);
}

void debug_probe_init(void) {
    DAP_Setup();
}

void debug_probe_get_stats(debug_probe_stats_t *out) {
    *out = stats;
    out->connected = probe_active;
}

void debug_probe_reset_stats(void) {
    stats.packets = 0;
    stats.last_us = 0;
    stats.max_us = 0;
}

void debug_probe_disconnect(void) {
    debug_probe_port_off();
    response_pending = false;
    DAP_Setup();
}

static bool valid_request(const uint8_t *request, size_t length) {
    size_t input = 1, output = 1;
    unsigned count;
    if (!length) return false;
    switch (request[0]) {
        case ID_DAP_Info:
        case ID_DAP_Connect:
        case ID_DAP_SWD_Configure:
            input += 1;
            break;
        case ID_DAP_HostStatus:
        case ID_DAP_Delay:
            input += 2;
            break;
        case ID_DAP_Disconnect:
        case ID_DAP_ResetTarget:
            break;
        case ID_DAP_TransferConfigure:
        case ID_DAP_WriteABORT:
            input += 5;
            break;
        case ID_DAP_SWJ_Pins:
            input += 6;
            break;
        case ID_DAP_SWJ_Clock:
            input += 4;
            break;
        case ID_DAP_SWJ_Sequence:
            if (length < 2) return false;
            input += 1 + ((request[1] ? request[1] : 256u) + 7u) / 8u;
            break;
        case ID_DAP_Transfer:
            if (length < 3) return false;
            count = request[2];
            input = 3;
            output = 3;
            while (count--) {
                if (input >= length) return false;
                uint8_t transfer = request[input++];
                if (!(transfer & DAP_TRANSFER_RnW) || (transfer & DAP_TRANSFER_MATCH_VALUE))
                    input += 4;
                if ((transfer & DAP_TRANSFER_RnW) && !(transfer & DAP_TRANSFER_MATCH_VALUE))
                    output += 4;
                if (transfer & DAP_TRANSFER_TIMESTAMP) output += 4;
                if (input > length || output > DAP_PACKET_SIZE) return false;
            }
            break;
        case ID_DAP_TransferBlock:
            if (length < 5) return false;
            count = request[2] | ((unsigned)request[3] << 8);
            input = 5;
            output = 4;
            if (request[4] & DAP_TRANSFER_RnW) output += count * 4u;
            else input += count * 4u;
            break;
        case ID_DAP_SWD_Sequence:
            if (length < 2) return false;
            count = request[1];
            input = 2;
            output = 2;
            while (count--) {
                if (input >= length) return false;
                uint8_t sequence = request[input++];
                unsigned bits = sequence & SWD_SEQUENCE_CLK;
                unsigned bytes = ((bits ? bits : 64u) + 7u) / 8u;
                if (sequence & SWD_SEQUENCE_DIN) output += bytes;
                else input += bytes;
                if (input > length || output > DAP_PACKET_SIZE) return false;
            }
            break;
        default:
            return false;
    }
    return input <= length && output <= DAP_PACKET_SIZE;
}

void debug_probe_task(void) {
    if (response_pending && tud_hid_ready() &&
        tud_hid_report(0, response, sizeof(response))) {
        response_pending = false;
    }
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id,
                               hid_report_type_t report_type, uint8_t *buffer,
                               uint16_t requested_length) {
    (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)requested_length;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
                           hid_report_type_t report_type, const uint8_t *buffer,
                           uint16_t size) {
    (void)instance; (void)report_id;
    if (report_type != HID_REPORT_TYPE_OUTPUT || response_pending) return;
    memset(response, 0, sizeof(response));
    if (!valid_request(buffer, size)) {
        response[0] = ID_DAP_Invalid;
    } else if (!probe_active &&
               (buffer[0] == ID_DAP_SWJ_Pins || buffer[0] == ID_DAP_SWJ_Sequence ||
                buffer[0] == ID_DAP_SWD_Sequence)) {
        response[0] = buffer[0];
        response[1] = DAP_ERROR;
    } else {
        uint32_t start = time_us_32();
        DAP_ProcessCommand(buffer, response);
        stats.last_us = time_us_32() - start;
        if (stats.last_us > stats.max_us) stats.max_us = stats.last_us;
        stats.packets++;
    }
    response_pending = true;
}
