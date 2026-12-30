#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../debug_probe.c"

static bool gpio_direction[64];
static bool gpio_value[64];
static uint8_t sent[64];
static uint8_t target_bits[36];
static unsigned target_bit;
static bool target_reply;

static unsigned events[16];
static unsigned event_count;
void gpio_set_dir(unsigned pin, bool output) {
    gpio_direction[pin] = output;
    if (event_count < 16) events[event_count++] = pin;
}
void gpio_put(unsigned pin, bool value) {
    gpio_value[pin] = value;
    if (event_count < 16) events[event_count++] = pin;
}
void gpio_init(unsigned pin) { gpio_direction[pin] = false; }
bool gpio_get(unsigned pin) {
    if (pin == PICOLAB_MANAGED_PINS[DEBUG_PROBE_SWDIO_INDEX] &&
        !gpio_direction[pin] && target_reply && target_bit < sizeof(target_bits))
        return target_bits[target_bit++];
    return gpio_value[pin];
}
uint32_t clock_get_hz(int clock) { (void)clock; return 192000000; }
uint32_t time_us_32(void) { return 0; }
bool tud_hid_ready(void) { return true; }
bool tud_hid_report(uint8_t report_id, const void *data, uint16_t length) {
    assert(report_id == 0 && length == sizeof(sent));
    memcpy(sent, data, length);
    return true;
}
static void send(const uint8_t *request, uint16_t length) {
    tud_hid_set_report_cb(0, 0, HID_REPORT_TYPE_OUTPUT, request, length);
    debug_probe_task();
}

int main(void) {
    const uint8_t connect[] = { ID_DAP_Connect, 1 };
    const uint8_t disconnect[] = { ID_DAP_Disconnect };
    const uint8_t truncated[] = { ID_DAP_Transfer, 0, 1, 0 };
    const uint8_t oversized[] = { ID_DAP_TransferBlock, 0, 16, 0, DAP_TRANSFER_RnW };
    const uint8_t read_block[] = { ID_DAP_TransferBlock, 0, 15, 0, DAP_TRANSFER_RnW };
    const uint8_t sequence[] = { ID_DAP_SWD_Sequence, 1, SWD_SEQUENCE_DIN };
    const uint8_t read_dp[] = { ID_DAP_Transfer, 0, 1, DAP_TRANSFER_RnW };
    const uint8_t packet_count[] = { ID_DAP_Info, DAP_ID_PACKET_COUNT };
    const uint8_t capabilities[] = { ID_DAP_Info, DAP_ID_CAPABILITIES };
    const uint8_t configure[] = { ID_DAP_TransferConfigure, 0, 0xFF, 0xFF, 0, 0 };

    debug_probe_init();
    send(configure, sizeof(configure));
    assert(DAP_Data.transfer.retry_count == DAP_MAX_TRANSFER_RETRY);
    send(packet_count, sizeof(packet_count));
    assert(sent[0] == ID_DAP_Info && sent[1] == 1 && sent[2] == 1);
    send(capabilities, sizeof(capabilities));
    assert(sent[0] == ID_DAP_Info && sent[1] == 1 && (sent[2] & 0x13) == 1);
    send(connect, sizeof(connect));
    assert(sent[0] == ID_DAP_Connect && debug_probe_pin_owned(6) && debug_probe_pin_owned(7));
    assert(gpio_direction[PICOLAB_MANAGED_PINS[6]] && gpio_direction[PICOLAB_MANAGED_PINS[7]]);
#if PICOLAB_HAS_EXT_DIR_CTRL
    assert(gpio_value[PICOLAB_DIR_CTRL_PINS[6]] == PICOLAB_DIR_OUT_LEVEL);
    event_count = 0;
    debug_probe_swdio_direction(false);
    assert(events[0] == PICOLAB_MANAGED_PINS[7] && events[1] == PICOLAB_DIR_CTRL_PINS[7]);
    event_count = 0;
    debug_probe_swdio_direction(true);
    assert(events[0] == PICOLAB_DIR_CTRL_PINS[7] && events[1] == PICOLAB_MANAGED_PINS[7]);
    debug_probe_swdio_direction(false);
    assert(!gpio_direction[PICOLAB_MANAGED_PINS[7]]);
    assert(gpio_value[PICOLAB_DIR_CTRL_PINS[7]] != PICOLAB_DIR_OUT_LEVEL);
    debug_probe_swdio_direction(true);
#endif
    send(truncated, sizeof(truncated));
    assert(sent[0] == ID_DAP_Invalid);
    send(oversized, sizeof(oversized));
    assert(sent[0] == ID_DAP_Invalid);
    send(read_block, sizeof(read_block));
    assert(sent[0] == ID_DAP_TransferBlock);
    const uint32_t value = 0x12345678;
    target_bits[0] = 1;
    for (unsigned i = 0; i < 32; ++i) target_bits[3 + i] = (value >> i) & 1u;
    target_bits[35] = __builtin_popcount(value) & 1u;
    target_bit = 0;
    target_reply = true;
    send(read_dp, sizeof(read_dp));
    target_reply = false;
    assert(sent[0] == ID_DAP_Transfer && sent[1] == 1 && sent[2] == DAP_TRANSFER_OK);
    assert(sent[3] == 0x78 && sent[4] == 0x56 && sent[5] == 0x34 && sent[6] == 0x12);
    target_bits[35] ^= 1u;
    target_bit = 0;
    target_reply = true;
    send(read_dp, sizeof(read_dp));
    target_reply = false;
    assert(sent[0] == ID_DAP_Transfer && sent[1] == 0 && sent[2] == DAP_TRANSFER_ERROR);
    send(sequence, sizeof(sequence));
    assert(sent[0] == ID_DAP_SWD_Sequence);
    send(disconnect, sizeof(disconnect));
    assert(!debug_probe_pin_owned(6) && !debug_probe_pin_owned(7));
    assert(!gpio_direction[PICOLAB_MANAGED_PINS[6]] && !gpio_direction[PICOLAB_MANAGED_PINS[7]]);
    send(sequence, sizeof(sequence));
    assert(sent[0] == ID_DAP_SWD_Sequence && sent[1] == DAP_ERROR);
    send(connect, sizeof(connect));
    debug_probe_disconnect();
    assert(!debug_probe_pin_owned(6) && !debug_probe_pin_owned(7));
    debug_probe_stats_t stats;
    debug_probe_get_stats(&stats);
    assert(stats.packets > 0 && !stats.connected);
    debug_probe_reset_stats();
    debug_probe_get_stats(&stats);
    assert(stats.packets == 0 && stats.max_us == 0);
    puts("debug probe tests passed");
    return 0;
}
