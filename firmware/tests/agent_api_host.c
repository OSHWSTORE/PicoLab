// Runs the agent API on the computer with fake hardware. See agent_api_test.js.
// Input lines:  tool<TAB>page<TAB>version|method|name<TAB>body   (tool "mcp" for MCP requests)
//               !name value   changes the fake hardware
// Output: status<TAB>reply<0x1E>, as the tool list contains line breaks
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agent_api.h"
#include "agent_watch.h"

static uint32_t now, reserved, readings, received, baud = 115200;
static bool capture, regulator_ok = true, sda = true, scl = true, stuck_flash;
static core_pin_t pins[8];
static int pin_writes, power_calls, probe_pin = -1;
static core_power_t power = { true, true, true, false, 1100, 500 };
static uint8_t ring[AGENT_UART_RING_SIZE], record[CORE_RECORD_SIZE], sent[2048];
static size_t sent_length;
static char answer[256];
static uint32_t answer_at;
static int load_percent = 100;

void core_info(core_info_t *info) { *info = (core_info_t){ .serial = "TEST", .version = "1.0.0", .chip = "fake", .uptime_s = 5 }; }
uint32_t core_now_ms(void) { return now; }
uint32_t core_reserved_ports(void) { return reserved; }
bool core_capture_running(void) { return capture; }
void core_pin_read(int pin, core_pin_t *state) { *state = pins[pin]; }
bool core_pin_probe_owned(int pin) { return pin == probe_pin; }
void core_pin_input(int pin) { agent_pin_changed(pin); pins[pin].mode = PIN_MODE_IN; pin_writes++; }
void core_pin_output(int pin, bool level) { agent_pin_changed(pin); pins[pin].mode = PIN_MODE_OUT; pins[pin].level = level; pin_writes++; }
uint32_t core_pwm_min_hz(void) { return 12; }
void core_pin_pwm(int pin, uint32_t hz, int duty) {
    agent_pin_changed(pin);
    pins[pin].mode = PIN_MODE_PWM;
    if (hz) pins[pin].pwm_hz = (float)hz;
    pins[pin].pwm_duty = duty;
    pin_writes++;
}
void core_pin_pull(int pin, bool up) { pins[pin].pull_up = up; pin_writes++; }
void core_pin_drive(int pin, int ma) { pins[pin].drive_ma = ma; pin_writes++; }
pwm_sharing_t core_pwm_sharing(int a, int b) { return a + b == 6 && a != b ? PWM_SAME_FREQUENCY : PWM_INDEPENDENT; }
uint8_t core_digital_levels(void) {
    uint8_t levels = 0;
    for (int i = 0; i < 8; i++) levels |= (uint8_t)(pins[i].level << i);
    return levels;
}
uint32_t core_reading_count(void) { return readings; }
bool core_analog_available(int channel) { return channel < 4; }
float core_analog_volts(int channel) { return (float)channel + (readings % 2 ? 0.5f : 0.0f); }
int core_psu_reading(psu_reading_t reading) {
    return reading == PSU_ADJ_MV ? (power.enabled ? power.millivolts * load_percent / 100 : 0) : 10 * (reading + 1);
}
void core_power_read(core_power_t *state) { *state = power; }
bool psu_adj_voltage_valid(float volts) { return volts > 0.7999f && volts < 5.0001f; }
bool psu_adj_current_valid(unsigned int ma) { return ma >= 50 && ma <= 5000 && ma % 50 == 0; }
bool psu_set_adj_voltage(float volts) { agent_power_changed(); power_calls++; power.millivolts = (int)(volts * 1000 + 0.5f); return power.voltage_known = regulator_ok; }
bool psu_set_adj_current(unsigned int ma) { agent_power_changed(); power_calls++; power.current_limit_ma = (int)ma; return power.current_known = regulator_ok; }
bool psu_set_rail_state(const char *output, bool on) { assert(!strcmp(output, "adj")); agent_power_changed(); power_calls++; if (regulator_ok) power.enabled = on; return power.state_known = regulator_ok; }
uint32_t core_i2c_speed(void) { return 100000; }
void core_i2c_lines(bool *a, bool *b) { *a = sda; *b = scl; }
i2c_result_t core_i2c_scan(uint32_t speed, uint8_t found[I2C_SCAN_MAX_DEVICES], int *count) {
    (void)speed;
    found[0] = 0x3C;
    *count = 1;
    return sda && scl ? I2C_OK : I2C_TIMEOUT;
}
i2c_result_t core_i2c_transfer(uint32_t speed, uint8_t address, const uint8_t *tx, size_t n, uint8_t *rx, size_t m) {
    (void)speed;
    if (address != 0x3C) return I2C_NO_ADDRESS;
    for (size_t i = 0; i < m; i++) rx[i] = (uint8_t)((n ? tx[0] : 0) + i);
    return I2C_OK;
}
uint32_t core_spi_speed(void) { return 1000000; }
void core_spi_transfer(uint32_t speed, int mode, int cs, const uint8_t *tx, size_t n, uint8_t *both, uint8_t pad, uint8_t *rx, size_t m) {
    (void)speed; (void)mode; (void)pad;
    if (cs >= 0) core_pin_output(cs, true);
    if (both) memcpy(both, tx, n);
    memset(rx, 0xFF, m);
}
uint32_t core_uart_baud(void) { return baud; }
bool core_uart_set_baud(uint32_t value) { baud = value; return true; }
bool core_uart_send(const uint8_t *data, size_t n) { memcpy(sent, data, n); sent_length = n; answer_at = now + 20; return true; }
bool core_uart_sending(void) { return false; }
uint32_t core_uart_received(void) { return received; }
uint8_t core_uart_byte(uint32_t position) { return ring[position % AGENT_UART_RING_SIZE]; }
const uint8_t *core_record_read(void) { return record; }
bool core_record_write(const uint8_t *page) { if (stuck_flash) return false; memcpy(record, page, sizeof(record)); return true; }

const char *agent_tools_json(size_t *length) {
    static char text[32768];
    FILE *file = fopen(getenv("TOOLS"), "rb");
    *length = fread(text, 1, sizeof(text), file);
    fclose(file);
    return text;
}

static void receive(const char *text) {
    for (; *text; text++) {
        char c = *text == '~' ? '\n' : *text == '`' ? (char)0xC3 : *text == '^' ? (char)0xA9 : *text;
        ring[received++ % AGENT_UART_RING_SIZE] = (uint8_t)c;
    }
}
static void tick(void) {
    now++;
    if (now % 2 == 0 && !capture) readings++;
    if (answer[0] && answer_at && now >= answer_at) {
        receive(answer);
        answer[0] = '\0';
    }
}

static void fake(const char *name, const char *text) {
    int value = atoi(text);
    if (!strcmp(name, "reserved")) reserved = (uint32_t)value;
    else if (!strcmp(name, "capture")) capture = value;
    else if (!strcmp(name, "regulator")) regulator_ok = value;
    else if (!strcmp(name, "probe")) probe_pin = value;
    else if (!strcmp(name, "sda")) sda = value;
    else if (!strcmp(name, "load")) load_percent = value;
    else if (!strcmp(name, "minutes")) for (value *= 60; value--; now += 1000) agent_task();
    else if (!strcmp(name, "user_pin")) core_pin_output(value, true);
    else if (!strcmp(name, "user_power")) psu_set_rail_state("adj", value);
    else if (!strcmp(name, "volts")) power.millivolts = value;
    else if (!strcmp(name, "stuck_flash")) stuck_flash = value;
    else if (!strcmp(name, "reload")) agent_limits_load();
    else if (!strcmp(name, "break_record")) record[4] ^= 1;
    else if (!strcmp(name, "answer")) { snprintf(answer, sizeof(answer), "%s", text); answer_at = 0; }
    else if (!strcmp(name, "receive")) receive(text);
    else if (!strcmp(name, "flood")) while (value--) receive("x");
    else if (!strcmp(name, "counts")) { printf("0\t{\"pins\":%d,\"power\":%d,\"sent\":%d}\x1e", pin_writes, power_calls, (int)sent_length); }
    else if (!strcmp(name, "concurrent")) {
        // Two waiting requests at once: the second UART user is refused, others still run
        static const char body[] = "{\"timeout_ms\":200}", none[] = "{}";
        agent_request_t a = { .tool = "uart", .body = body, .body_length = sizeof(body) - 1 }, b = a;
        agent_request_t c = { .tool = "get_state", .body = none, .body_length = 2 };
        assert(!agent_poll(&a));
        assert(agent_poll(&b) && b.status == 409);
        assert(agent_poll(&c) && c.status == 200);
        agent_release(&b);
        agent_release(&c);
        agent_release(&a); // As when the connection is lost
        agent_request_t d = { .tool = "uart", .body = body, .body_length = sizeof(body) - 1 };
        assert(!agent_poll(&d));
        agent_release(&d);
    } else assert(!"unknown fake");
}

int main(void) {
    static char line[70000];
    for (int i = 0; i < 8; i++) pins[i] = (core_pin_t){ .drive_ma = 4, .pwm_hz = 1000 };
    memset(record, 0xFF, sizeof(record));
    agent_limits_load();
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = '\0';
        if (line[0] == '!') {
            char *value = strchr(line, ' ');
            if (value) *value++ = '\0';
            fake(line + 1, value ? value : "");
            continue;
        }
        char *page = strchr(line, '\t') + 1, *headers = strchr(page, '\t') + 1, *body = strchr(headers, '\t') + 1;
        page[-1] = headers[-1] = body[-1] = '\0';
        // An exact copy, so that the address sanitizer finds reads behind the end
        size_t length = strlen(body);
        char *copy = malloc(length);
        memcpy(copy, body, length);
        agent_request_t request = { .mcp = !strcmp(line, "mcp"), .from_page = page[0] == '1', .body = copy, .body_length = length };
        snprintf(request.tool, sizeof(request.tool), "%s", line);
        for (int i = 0; i < AGENT_HEADERS; i++) {
            char *next = strchr(headers, '|');
            if (next) *next++ = '\0';
            if (headers[0]) request.headers[i] = headers;
            headers = next ? next : "";
        }
        int polls = 0;
        while (!agent_poll(&request)) {
            tick();
            assert(++polls < 10000);
        }
        assert(!request.reply.failed);
        printf("%d\t%.*s\x1e", request.status, (int)request.reply.length, request.reply.data ? request.reply.data : "");
        agent_release(&request);
        free(copy);
    }
    json_out_t out = { 0 };
    agent_describe(&out);
    printf("0\t%.*s\x1e", (int)out.length, out.data);
    json_out_free(&out);
    return 0;
}
