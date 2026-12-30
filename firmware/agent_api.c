#include "agent_api.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent_watch.h"

#define NUM_PINS PICOLAB_NUM_DIGITAL_PINS
#define NUM_ANALOG PICOLAB_NUM_ANALOG_CHANNELS
#define ALL_PINS ((1u << NUM_PINS) - 1u)
#define PAGE_CURRENT_MAX_MA 500 // The same maximum as on the web page
#define TRANSFER_TX_MAX 256u
#define TRANSFER_RX_MAX 256u
#define I2C_TRANSFER_MAX 128u

typedef enum { TOOL_BUSY, TOOL_DONE, TOOL_FAILED } tool_result_t;
typedef struct agent_tool {
    const char *name;
    tool_result_t (*run)(agent_request_t *request, json_t args);
    enum { TOOL_READS, TOOL_CHANGES, TOOL_FOR_PAGE } kind;
} agent_tool_t;

#define ASK_USER_LIMIT "Only the user can change this limit, on the web page under Settings > AI agents. Ask them if it is needed."

// Only one request at a time may read the UART or change the power supply
static agent_request_t *uart_owner;
static agent_request_t *power_owner;
static uint32_t uart_read_position;
static uint32_t uart_lost_bytes;

/* Limits */

#define LIMITS_MAGIC 0x504C4C32u // "PLL2"
#define AUTO_OFF_MAX_MINUTES 1440
typedef struct {
    uint32_t magic;
    uint16_t max_millivolts;
    uint16_t max_current_ma;
    uint32_t allowed_pins;
    uint32_t auto_off_minutes;
    uint32_t check;
} limits_record_t;

#define DEFAULT_LIMITS { 3300, PAGE_CURRENT_MAX_MA, ALL_PINS, 10 }
static const agent_limits_t default_limits = DEFAULT_LIMITS;
static agent_limits_t limits = DEFAULT_LIMITS;

static uint32_t limits_check(const limits_record_t *record) {
    return ~(record->magic ^ ((uint32_t)record->max_millivolts << 16 | record->max_current_ma) ^ ((record->allowed_pins | record->auto_off_minutes << 8) * 0x01000193u));
}

const agent_limits_t *agent_limits(void) { return &limits; }

void agent_limits_load(void) {
    limits_record_t record;
    const uint8_t *stored = core_record_read();
    limits = default_limits;
    if (!stored) return;
    memcpy(&record, stored, sizeof(record));
    if (record.magic != LIMITS_MAGIC || record.check != limits_check(&record)) return;
    limits.max_millivolts = record.max_millivolts;
    limits.max_current_ma = record.max_current_ma;
    limits.allowed_pins = (uint8_t)record.allowed_pins;
    limits.auto_off_minutes = (int)record.auto_off_minutes;
}

static bool limits_save(const agent_limits_t *changed) {
    uint8_t page[CORE_RECORD_SIZE];
    limits_record_t record = { LIMITS_MAGIC, (uint16_t)changed->max_millivolts, (uint16_t)changed->max_current_ma,
                               changed->allowed_pins, (uint32_t)changed->auto_off_minutes, 0 };
    record.check = limits_check(&record);
    memset(page, 0xFF, sizeof(page));
    memcpy(page, &record, sizeof(record));
    return core_record_write(page);
}

/* Errors and arguments */

// Describes what went wrong, so that the caller can correct it without guessing. Returns false.
__attribute__((format(printf, 5, 6)))
static bool fail(agent_request_t *r, int status, const char *code, const char *hint, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(r->error.message, sizeof(r->error.message), format, args);
    va_end(args);
    r->error.status = status;
    r->error.code = code;
    r->error.hint = hint;
    r->error.field[0] = r->error.allowed[0] = '\0';
    return false;
}

__attribute__((format(printf, 5, 6)))
static bool fail_value(agent_request_t *r, const char *field, const char *hint, const char *message, const char *allowed, ...) {
    va_list args;
    fail(r, 400, "invalid_value", hint, "%s", message);
    snprintf(r->error.field, sizeof(r->error.field), "%s", field);
    va_start(args, allowed);
    vsnprintf(r->error.allowed, sizeof(r->error.allowed), allowed, args);
    va_end(args);
    return false;
}

// Refuses unknown and repeated names, as a misspelled setting would otherwise be ignored silently
static bool check_names(agent_request_t *r, json_t args, const char *prefix, const char *const names[]) {
    json_t name, value;
    uint32_t seen = 0;
    if (!args.start) return true;
    if (json_type(args) != '{') return fail(r, 400, "invalid_request", NULL, "The arguments must be a JSON object");
    for (json_iter_t iter = json_iter(args); json_next(&iter, &name, &value);) {
        int index = 0;
        while (names[index] && !json_equals(name, names[index])) index++;
        if (names[index] && !(seen & (1u << index))) {
            seen |= 1u << index;
            continue;
        }
        char text[40] = "";
        json_string(name, text, sizeof(text), NULL);
        fail(r, 400, names[index] ? "repeated_field" : "unknown_field", NULL, "%s \"%s%s\"",
             names[index] ? "The same field was given twice:" : "There is no field", prefix, text);
        snprintf(r->error.field, sizeof(r->error.field), "%s%.20s", prefix, text);
        size_t used = 0;
        for (int i = 0; names[i] && used < sizeof(r->error.allowed); i++) {
            used += (size_t)snprintf(r->error.allowed + used, sizeof(r->error.allowed) - used, i ? ", %s" : "%s", names[i]);
        }
        if (!names[0]) snprintf(r->error.allowed, sizeof(r->error.allowed), "no fields");
        return false;
    }
    return true;
}

static const char *joined(char *out, size_t size, const char *prefix, const char *name) {
    snprintf(out, size, "%s%s", prefix, name);
    return out;
}

// Reads an optional whole number. *value is left alone when it is missing.
static bool arg_int(agent_request_t *r, json_t args, const char *prefix, const char *name, int minimum, int maximum, int *value) {
    json_t item = json_get(args, name);
    double number;
    char field[40];
    if (!item.start) return true;
    if (!json_number(item, &number) || number != floor(number) || number < minimum || number > maximum) {
        return fail_value(r, joined(field, sizeof(field), prefix, name), NULL,
                          json_type(item) == '0' ? "The number is not in the allowed range" : "This must be a whole number",
                          "whole number from %d to %d", minimum, maximum);
    }
    *value = (int)number;
    return true;
}

static bool arg_bool(agent_request_t *r, json_t args, const char *name, int *value) {
    json_t item = json_get(args, name);
    char type = json_type(item);
    if (!type) return true;
    if (type != 't' && type != 'f') return fail_value(r, name, NULL, "This must be true or false", "true, false");
    *value = type == 't';
    return true;
}

// Finds an optional word in a list. *index is left alone when it is missing.
static bool arg_word(agent_request_t *r, json_t args, const char *prefix, const char *name, const char *const words[], int *index) {
    json_t item = json_get(args, name);
    char field[40], allowed[120] = "";
    size_t used = 0;
    if (!item.start) return true;
    for (int i = 0; words[i]; i++) {
        if (json_equals(item, words[i])) {
            *index = i;
            return true;
        }
        used += (size_t)snprintf(allowed + used, sizeof(allowed) - used, i ? ", \"%s\"" : "\"%s\"", words[i]);
    }
    return fail_value(r, joined(field, sizeof(field), prefix, name), NULL, "Unknown value", "%s", allowed);
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Reads bytes like "9F 00 01", "9F0001" or "0x9F,0x00"
static bool arg_hex(agent_request_t *r, json_t args, const char *name, uint8_t *out, size_t maximum, size_t *length) {
    static const char hint[] = "Write bytes as hexadecimal pairs, for example \"9F 00 01\"";
    json_t item = json_get(args, name);
    *length = 0;
    if (!item.start) return true;
    if (json_type(item) != '"') return fail_value(r, name, hint, "This must be a string of hexadecimal bytes", "hex string");
    const char *p = item.start + 1, *end = item.end - 1;
    while (p < end) {
        if (*p == ' ' || *p == ',' || *p == ':' || *p == '-') {
            p++;
            continue;
        }
        if (end - p >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
        int high = end - p >= 2 ? hex_nibble(p[0]) : -1;
        int low = high >= 0 ? hex_nibble(p[1]) : -1;
        if (low < 0) return fail_value(r, name, hint, "This is not a list of complete hexadecimal bytes", "hex string");
        if (*length >= maximum) {
            return fail_value(r, name, "Split the data into several transfers", "Too many bytes", "up to %u bytes", (unsigned)maximum);
        }
        out[(*length)++] = (uint8_t)(high << 4 | low);
        p += 2;
    }
    return true;
}

static void add_hex(json_out_t *out, const char *key, const uint8_t *data, size_t length) {
    static const char digits[] = "0123456789ABCDEF";
    char *text = malloc(length * 2 + 1);
    if (!text) {
        out->failed = true;
        return;
    }
    for (size_t i = 0; i < length; i++) {
        text[i * 2] = digits[data[i] >> 4];
        text[i * 2 + 1] = digits[data[i] & 15];
    }
    json_add_text(out, key, text, length * 2);
    free(text);
}

// "D1" to "D8" -> 0 to 7
static int pin_index(json_t name) {
    char text[4];
    size_t length;
    if (!json_string(name, text, sizeof(text), &length) || length != 2 || text[0] != 'D') return -1;
    int index = text[1] - '1';
    return index >= 0 && index < NUM_PINS ? index : -1;
}

static const char *pin_name(int pin) {
    static const char names[NUM_PINS][3] = { "D1", "D2", "D3", "D4", "D5", "D6", "D7", "D8" };
    return names[pin];
}

static void add_pin_list(json_out_t *out, const char *key, uint32_t pins) {
    json_open(out, key, '[');
    for (int i = 0; i < NUM_PINS; i++) {
        if (pins & (1u << i)) json_add_string(out, NULL, pin_name(i));
    }
    json_close(out, ']');
}

static const char *port_name(uint32_t port) {
    return port == PORT_UART ? "UART" : port == PORT_I2C ? "I2C" : port == PORT_SPI ? "SPI" : port == PORT_GPIO ? "GPIO" : "power supply";
}

static bool port_free(agent_request_t *r, uint32_t port) {
    if (!(core_reserved_ports() & port)) return true;
    return fail(r, 409, "in_use", "Wait and try again, or ask the user to stop the script in the Automation window.",
                "The %s is reserved by an automation script running in the user's browser", port_name(port));
}

static bool pin_usable(agent_request_t *r, int pin, const char *field) {
    if (!(limits.allowed_pins & (1u << pin))) {
        fail(r, 403, "not_allowed", ASK_USER_LIMIT, "The user does not allow agents to use %s", pin_name(pin));
    } else if (core_pin_probe_owned(pin)) {
        fail(r, 409, "in_use", "Use another pin, or close the debugger first.",
             "%s is used by the built-in SWD debug probe", pin_name(pin));
    } else {
        return port_free(r, PORT_GPIO);
    }
    snprintf(r->error.field, sizeof(r->error.field), "%s", field);
    return false;
}

static uint32_t elapsed(const agent_request_t *r) { return core_now_ms() - r->started_ms; }

/* get_state */

static void add_pin(json_out_t *out, int pin) {
    static const char *const modes[] = { "in", "out", "pwm" };
    core_pin_t state;
    core_pin_read(pin, &state);
    json_open(out, pin_name(pin), '{');
    if (core_pin_probe_owned(pin)) {
        json_add_string(out, "used_by", "debug probe");
    } else {
        json_add_string(out, "mode", modes[state.mode]);
        if (state.mode == PIN_MODE_PWM) {
            json_add_int(out, "pwm_duty", state.pwm_duty);
            json_add_fixed(out, "pwm_freq_hz", state.pwm_hz, 2);
        } else {
            json_add_int(out, "level", state.level);
        }
        json_add_string(out, "pull", state.pull_up ? "up" : "none");
        json_add_int(out, "drive_ma", state.drive_ma);
    }
    json_close(out, '}');
}

static void add_limits(json_out_t *out) {
    json_open(out, "limits", '{');
    if (PICOLAB_HAS_ADJ_RAIL) {
        json_add_fixed(out, "max_voltage", limits.max_millivolts / 1000.0, 3);
        json_add_int(out, "max_current_ma", limits.max_current_ma);
    }
    add_pin_list(out, "allowed_pins", limits.allowed_pins);
    json_add_int(out, "auto_off_minutes", limits.auto_off_minutes);
    json_close(out, '}');
}

static void add_power_setting(json_out_t *out) {
    core_power_t power;
    core_power_read(&power);
    // A setting that the regulator did not confirm is unknown, not the last one
    if (power.state_known) json_add_bool(out, "enabled", power.enabled);
    else json_add_null(out, "enabled");
    if (power.voltage_known) json_add_fixed(out, "set_voltage", power.millivolts / 1000.0, 3);
    else json_add_null(out, "set_voltage");
    if (power.current_known) json_add_int(out, "current_limit_ma", power.current_limit_ma);
    else json_add_null(out, "current_limit_ma");
}

static uint32_t uart_unread(void) {
    uint32_t received = core_uart_received(), unread = received - uart_read_position;
    if (unread > AGENT_UART_RING_SIZE) {
        uart_lost_bytes += unread - AGENT_UART_RING_SIZE;
        uart_read_position = received - AGENT_UART_RING_SIZE;
        unread = AGENT_UART_RING_SIZE;
    }
    return unread;
}

// The Pico.Lab boards have level shifters between the chip and the connectors
#if PICOLAB_HAS_EXT_DIR_CTRL
#define LOGIC_LEVEL_TEXT "D1-D8, I2C, SPI and UART use the voltage wired to VTAR (1.65-5.5 V), which cannot be measured here. " \
                         "Without VTAR no signal passes, and the levels shown here do not prove what is at the connector."
#define CHECK_VTAR "Check that VTAR is wired to the device's logic voltage; without it no signal passes. "
#else
#define LOGIC_LEVEL_TEXT "D1-D8, I2C, SPI and UART use 3.3 V. A higher voltage can damage the board."
#define CHECK_VTAR ""
#endif

static tool_result_t tool_get_state(agent_request_t *r, json_t args) {
    static const char *const names[] = { NULL };
    json_out_t *out = &r->reply;
    core_info_t info;
    char key[4];
    if (!check_names(r, args, "", names)) return TOOL_FAILED;

    core_info(&info);
    json_open(out, "device", '{');
    json_add_string(out, "board", PICOLAB_BOARD_NAME);
    json_add_string(out, "firmware", info.version);
    json_add_string(out, "serial", info.serial);
    json_add_int(out, "uptime_s", (long)info.uptime_s);
    json_close(out, '}');
    json_add_string(out, "logic_level", LOGIC_LEVEL_TEXT);

    json_open(out, "pins", '{');
    for (int i = 0; i < NUM_PINS; i++) add_pin(out, i);
    json_close(out, '}');

    // While a capture runs the last readings are old, so they are left out
    bool fresh = !core_capture_running();
    json_open(out, "analog_v", '{');
    for (int i = 0; i < NUM_ANALOG; i++) {
        if (!core_analog_available(i)) continue;
        snprintf(key, sizeof(key), "A%d", i + 1);
        if (fresh) json_add_fixed(out, key, core_analog_volts(i), 3);
        else json_add_null(out, key);
    }
    json_close(out, '}');
    if (PICOLAB_HAS_ADJ_RAIL) {
        json_open(out, "power", '{');
        json_open(out, "adj", '{');
        add_power_setting(out);
        if (fresh) {
            json_add_fixed(out, "measured_voltage", core_psu_reading(PSU_ADJ_MV) / 1000.0, 3);
            json_add_int(out, "measured_ma", core_psu_reading(PSU_ADJ_MA));
        }
        json_close(out, '}');
        if (fresh) {
            json_add_int(out, "3v3_ma", core_psu_reading(PSU_3V3_MA));
            json_add_int(out, "5v_ma", core_psu_reading(PSU_5V_MA));
        }
        json_close(out, '}');
    }
    if (!fresh) json_add_string(out, "note", "The scope or logic analyzer is running, so there are no analog and power readings.");

    bool sda, scl;
    core_i2c_lines(&sda, &scl);
    json_open(out, "i2c", '{');
    json_add_int(out, "speed_hz", (long)core_i2c_speed());
    json_add_int(out, "sda_level", sda);
    json_add_int(out, "scl_level", scl);
    json_close(out, '}');
    json_open(out, "spi", '{');
    json_add_int(out, "speed_hz", (long)core_spi_speed());
    json_close(out, '}');
    json_open(out, "uart", '{');
    json_add_int(out, "baud", (long)core_uart_baud());
    json_add_int(out, "unread_bytes", (long)uart_unread());
    json_close(out, '}');

    uint32_t reserved = core_reserved_ports();
    json_open(out, "reserved_by_browser_script", '[');
    for (uint32_t port = PORT_UART; port <= PORT_POWER; port <<= 1) {
        if (reserved & port) json_add_string(out, NULL, port_name(port));
    }
    json_close(out, ']');
    agent_watch_add_outputs(out, "outputs_on_by_agents", agent_watch_outputs());
    if (agent_watch_stopped()) json_add_bool(out, "stopped_by_user", true);
    add_limits(out);
    return TOOL_DONE;
}

/* configure_pins */

typedef struct {
    int mode, level, pull, drive_ma, freq_hz, duty;
} pin_change_t;

static bool read_pin_change(agent_request_t *r, json_t item, const char *prefix, int *pin, pin_change_t *change) {
    static const char *const names[] = { "pin", "mode", "level", "pull", "drive_ma", "pwm_freq_hz", "pwm_duty", NULL };
    static const char *const modes[] = { "in", "out", "pwm", NULL };
    static const char *const pulls[] = { "none", "up", NULL };
    char field[40];
    *change = (pin_change_t){ -1, -1, -1, -1, -1, -1 };
    if (json_type(item) != '{') return fail_value(r, "pins", NULL, "Each entry must be an object with a pin name", "{\"pin\": \"D1\", ...}");
    if (!check_names(r, item, prefix, names)) return false;
    *pin = pin_index(json_get(item, "pin"));
    if (*pin < 0) return fail_value(r, joined(field, sizeof(field), prefix, "pin"), NULL, "This must be the name of a digital pin", "\"D1\" to \"D8\"");
    if (!arg_word(r, item, prefix, "mode", modes, &change->mode) ||
        !arg_int(r, item, prefix, "level", 0, 1, &change->level) ||
        !arg_word(r, item, prefix, "pull", pulls, &change->pull) ||
        !arg_int(r, item, prefix, "drive_ma", 2, 12, &change->drive_ma) ||
        !arg_int(r, item, prefix, "pwm_freq_hz", (int)core_pwm_min_hz(), 1000000, &change->freq_hz) ||
        !arg_int(r, item, prefix, "pwm_duty", 0, 100, &change->duty) ||
        !pin_usable(r, *pin, joined(field, sizeof(field), prefix, "pin"))) return false;
    int drive = change->drive_ma;
    if (drive > 0 && drive != 4 && drive != 8 && drive != 2 && drive != 12) {
        return fail_value(r, joined(field, sizeof(field), prefix, "drive_ma"), NULL, "This drive strength does not exist", "2, 4, 8, 12");
    }

    core_pin_t now;
    core_pin_read(*pin, &now);
    int mode = change->mode >= 0 ? change->mode : (int)now.mode;
    if (change->level >= 0 && mode != PIN_MODE_OUT) {
        return fail_value(r, joined(field, sizeof(field), prefix, "level"), "Add \"mode\": \"out\" to drive the pin.",
                          "Only an output has a level to set", "only with mode \"out\"");
    }
    if ((change->freq_hz >= 0 || change->duty >= 0) && mode != PIN_MODE_PWM) {
        return fail_value(r, joined(field, sizeof(field), prefix, change->duty >= 0 ? "pwm_duty" : "pwm_freq_hz"),
                          "Add \"mode\": \"pwm\" to start PWM.", "The pin is not in PWM mode", "only with mode \"pwm\"");
    }
    // Starting to drive a pin needs an explicit level, as a default could be the wrong one
    if (mode == PIN_MODE_OUT && now.mode != PIN_MODE_OUT && change->level < 0) {
        return fail_value(r, joined(field, sizeof(field), prefix, "level"), NULL, "Say which level the new output should drive", "0, 1");
    }
    if (mode == PIN_MODE_PWM && now.mode != PIN_MODE_PWM && change->duty < 0) {
        return fail_value(r, joined(field, sizeof(field), prefix, "pwm_duty"), NULL, "Say which duty the new PWM output should have", "0 to 100 (percent)");
    }
    if (mode == PIN_MODE_PWM && change->duty < 0) change->duty = now.pwm_duty;
    change->mode = mode;
    return true;
}

static bool check_pwm_sharing(agent_request_t *r, uint32_t selected, const pin_change_t change[NUM_PINS]) {
    for (int a = 0; a < NUM_PINS; a++) {
        if (!(selected & (1u << a)) || change[a].mode != PIN_MODE_PWM) continue;
        for (int b = 0; b < NUM_PINS; b++) {
            pwm_sharing_t sharing = a == b ? PWM_INDEPENDENT : core_pwm_sharing(a, b);
            if (sharing == PWM_INDEPENDENT) continue;
            core_pin_t other;
            core_pin_read(b, &other);
            bool in_request = (selected & (1u << b)) != 0;
            if ((in_request ? change[b].mode : (int)other.mode) != PIN_MODE_PWM) continue;
            int other_duty = in_request ? change[b].duty : other.pwm_duty;
            bool frequency_clash = change[a].freq_hz > 0 &&
                (in_request ? change[b].freq_hz != change[a].freq_hz : fabsf(other.pwm_hz - (float)change[a].freq_hz) > other.pwm_hz * 0.001f);
            if (frequency_clash || (sharing == PWM_SAME_OUTPUT && other_duty != change[a].duty)) {
                return fail(r, 409, "pwm_conflict",
                            "Give both pins the same frequency in one request, or use a pin that does not share it.",
                            "%s and %s share one PWM %s and cannot be set differently", pin_name(a), pin_name(b),
                            sharing == PWM_SAME_OUTPUT ? "signal" : "frequency");
            }
        }
    }
    return true;
}

static tool_result_t tool_configure_pins(agent_request_t *r, json_t args) {
    static const char *const names[] = { "pins", NULL };
    if (r->stage == 0) {
        pin_change_t change[NUM_PINS];
        json_t list = json_get(args, "pins"), item;
        uint32_t selected = 0;
        int index = 0;
        if (!check_names(r, args, "", names)) return TOOL_FAILED;
        if (json_type(list) != '[') {
            fail_value(r, "pins", NULL, "This must be a list of pin settings", "[{\"pin\": \"D1\", \"mode\": \"out\", \"level\": 1}, ...]");
            return TOOL_FAILED;
        }
        // Everything is checked before the first pin changes
        for (json_iter_t iter = json_iter(list); json_next(&iter, NULL, &item); index++) {
            char prefix[16];
            int pin;
            pin_change_t entry;
            snprintf(prefix, sizeof(prefix), "pins[%d].", index);
            if (!read_pin_change(r, item, prefix, &pin, &entry)) return TOOL_FAILED;
            if (selected & (1u << pin)) {
                fail_value(r, "pins", NULL, "A pin is listed twice", "each pin once");
                return TOOL_FAILED;
            }
            change[pin] = entry;
            selected |= 1u << pin;
        }
        if (!selected) {
            fail_value(r, "pins", "Use get_state to read the pins without changing them.", "The list is empty", "at least one pin");
            return TOOL_FAILED;
        }
        if (!check_pwm_sharing(r, selected, change)) return TOOL_FAILED;

        uint32_t driven = 0;
        for (int i = 0; i < NUM_PINS; i++) {
            if (!(selected & (1u << i))) continue;
            if (change[i].drive_ma > 0) core_pin_drive(i, change[i].drive_ma);
            if (change[i].pull >= 0) core_pin_pull(i, change[i].pull == 1);
            if (change[i].mode == PIN_MODE_IN) core_pin_input(i);
            else if (change[i].mode == PIN_MODE_OUT && change[i].level >= 0) core_pin_output(i, change[i].level == 1);
            else if (change[i].mode == PIN_MODE_PWM) core_pin_pwm(i, change[i].freq_hz > 0 ? (uint32_t)change[i].freq_hz : 0, change[i].duty);
            if (change[i].mode == PIN_MODE_PWM || (change[i].mode == PIN_MODE_OUT && change[i].level >= 0)) driven |= 1u << i;
        }
        agent_watch_own(driven);
        r->work.configure.pins = (uint8_t)selected;
        r->stage = 1;
        return TOOL_BUSY;
    }
    if (elapsed(r) < 3) return TOOL_BUSY; // The lines need a moment to settle
    json_open(&r->reply, "pins", '{');
    for (int i = 0; i < NUM_PINS; i++) {
        if (r->work.configure.pins & (1u << i)) add_pin(&r->reply, i);
    }
    json_close(&r->reply, '}');
    return TOOL_DONE;
}

/* set_power */

#define POWER_SETTLE_MS 100
#define POWER_MEASURE_MS 40

static bool power_available(agent_request_t *r) {
    if (PICOLAB_HAS_ADJ_RAIL) return true;
    return fail(r, 409, "not_available", "Power the circuit from another supply.", "This board has no adjustable power supply");
}

static bool power_failed(agent_request_t *r) {
    return fail(r, 502, "hardware_error", "Tell the user to check the output before touching the circuit. Trying again may work.",
                "The voltage regulator did not confirm the change, so the state of the output is unknown");
}

// Values of -1 are left alone
static bool apply_power(const core_power_t *now, int enable, int millivolts, int limit_ma) {
    if (enable == 0 && !psu_set_rail_state("adj", false)) return false;
    if (limit_ma > 0 && !psu_set_adj_current((unsigned)limit_ma)) return false;
    if (millivolts > 0 && !psu_set_adj_voltage((float)millivolts / 1000.0f)) return false;
    return enable != 1 || (now->state_known && now->enabled) || psu_set_rail_state("adj", true);
}

static bool start_power(agent_request_t *r, json_t args) {
    static const char *const names[] = { "enabled", "voltage", "current_limit_ma", NULL };
    core_power_t now;
    int enable = -1, limit_ma = -1, millivolts = -1;
    double volts;
    if (!check_names(r, args, "", names) || !power_available(r)) return false;
    if (!arg_bool(r, args, "enabled", &enable)) return false;

    json_t voltage = json_get(args, "voltage");
    double minimum = PICOLAB_RAIL_VOUT_MIN_MV / 1000.0, maximum = limits.max_millivolts / 1000.0;
    if (voltage.start) {
        if (!json_number(voltage, &volts)) return fail_value(r, "voltage", NULL, "This must be a number in volts", "%.2f to %.2f V", minimum, maximum);
        if (volts > maximum + 1e-6 && volts <= PICOLAB_RAIL_VOUT_MAX_MV / 1000.0) {
            fail_value(r, "voltage", ASK_USER_LIMIT, "", "%.2f to %.2f V", minimum, maximum);
            snprintf(r->error.message, sizeof(r->error.message), "%.2f V is above the %.2f V the user allows agents to set. Nothing was changed.", volts, maximum);
            r->error.code = "limit_exceeded";
            r->error.status = 403;
            return false;
        }
        if (volts < minimum - 1e-6 || volts > maximum + 1e-6) {
            return fail_value(r, "voltage", NULL, "The supply cannot output this voltage. Nothing was changed.", "%.2f to %.2f V", minimum, maximum);
        }
        millivolts = (int)lround(volts * 1000.0);
    }
    if (!arg_int(r, args, "", "current_limit_ma", 50, 5000, &limit_ma)) {
        snprintf(r->error.allowed, sizeof(r->error.allowed), "50 to %d mA in steps of 50", limits.max_current_ma);
        return false;
    }
    if (limit_ma > limits.max_current_ma) {
        fail_value(r, "current_limit_ma", ASK_USER_LIMIT, "", "50 to %d mA in steps of 50", limits.max_current_ma);
        snprintf(r->error.message, sizeof(r->error.message), "%d mA is above the %d mA the user allows agents to set. Nothing was changed.", limit_ma, limits.max_current_ma);
        r->error.code = "limit_exceeded";
        r->error.status = 403;
        return false;
    }
    if (limit_ma > 0 && limit_ma % 50) {
        return fail_value(r, "current_limit_ma", NULL, "The supply sets the current limit in steps of 50 mA", "50 to %d mA in steps of 50", limits.max_current_ma);
    }
    if (enable < 0 && millivolts < 0 && limit_ma < 0) {
        return fail(r, 400, "missing_field", "Use get_state to read the supply without changing it.",
                    "Give at least one of enabled, voltage and current_limit_ma");
    }
    if (!port_free(r, PORT_POWER)) return false;
    if (power_owner) return fail(r, 409, "busy", "Wait for the other request to finish.", "Another request is changing the power supply");

    // The user may have set more on the web page than agents are allowed to switch on
    core_power_read(&now);
    if (enable == 1 && millivolts < 0 && (!now.voltage_known || now.millivolts > limits.max_millivolts)) {
        return fail_value(r, "voltage", NULL, now.voltage_known ? "The voltage set now is above the limit for agents, so give a voltage as well"
                                                                : "The voltage set now is unknown, so give a voltage as well", "%.2f to %.2f V", minimum, maximum);
    }
    if (enable == 1 && limit_ma < 0 && (!now.current_known || now.current_limit_ma > limits.max_current_ma)) {
        return fail_value(r, "current_limit_ma", NULL, now.current_known ? "The current limit set now is above the limit for agents, so give one as well"
                                                                         : "The current limit set now is unknown, so give one as well", "50 to %d mA in steps of 50", limits.max_current_ma);
    }

    // Only switching on an output that is on already changes nothing, so it stays with whoever set it
    bool changes = enable != 1 || millivolts > 0 || limit_ma > 0 || !now.state_known || !now.enabled;
    bool applied = apply_power(&now, enable, millivolts, limit_ma);
    core_power_read(&now);
    if (changes && (!applied || !now.state_known || now.enabled)) agent_watch_own(AGENT_POWER_BIT);
    if (!applied) return power_failed(r);
    power_owner = r;
    memset(&r->work.power, 0, sizeof(r->work.power));
    return true;
}

static tool_result_t tool_set_power(agent_request_t *r, json_t args) {
    if (r->stage == 0) {
        if (!start_power(r, args)) return TOOL_FAILED;
        r->started_ms = core_now_ms();
        r->stage = 1;
        return TOOL_BUSY;
    }
    if (elapsed(r) < POWER_SETTLE_MS) return TOOL_BUSY;
    uint32_t count = core_reading_count();
    if (!core_capture_running() && count != r->work.power.last_count) {
        r->work.power.last_count = count;
        r->work.power.volts += core_psu_reading(PSU_ADJ_MV) / 1000.0;
        r->work.power.milliamps += core_psu_reading(PSU_ADJ_MA);
        r->work.power.samples++;
    }
    if (elapsed(r) < POWER_SETTLE_MS + POWER_MEASURE_MS) return TOOL_BUSY;

    core_power_t now;
    json_out_t *out = &r->reply;
    core_power_read(&now);
    add_power_setting(out);
    if (!r->work.power.samples) {
        json_add_string(out, "note", "Not measured, because the scope or logic analyzer is running.");
        return TOOL_DONE;
    }
    double volts = r->work.power.volts / r->work.power.samples, milliamps = r->work.power.milliamps / r->work.power.samples;
    json_add_fixed(out, "measured_voltage", volts, 3);
    json_add_fixed(out, "measured_ma", milliamps, 1);
    if (now.state_known && now.enabled && volts * 1000.0 < now.millivolts * 0.9) {
        json_add_string(out, "warning", "The output is well below the set voltage. The load may be drawing more than the current limit, or there is a short circuit.");
    }
    return TOOL_DONE;
}

/* measure */

enum { CHANNEL_ANALOG = NUM_PINS, CHANNEL_POWER = CHANNEL_ANALOG + NUM_ANALOG };
static const char *const channel_names[AGENT_CHANNELS] = {
    "D1", "D2", "D3", "D4", "D5", "D6", "D7", "D8", "A1", "A2", "A3", "A4", "5V_MA", "3V3_MA", "ADJ_MA", "ADJ_V"
};

static bool channel_available(int channel) {
    if (channel < CHANNEL_ANALOG) return true;
    return channel < CHANNEL_POWER ? core_analog_available(channel - CHANNEL_ANALOG) : PICOLAB_HAS_ADJ_RAIL;
}

static float channel_read(int channel, uint8_t levels) {
    if (channel < CHANNEL_ANALOG) return (float)((levels >> channel) & 1);
    if (channel < CHANNEL_POWER) return core_analog_volts(channel - CHANNEL_ANALOG);
    float reading = (float)core_psu_reading((psu_reading_t)(channel - CHANNEL_POWER));
    return channel - CHANNEL_POWER == PSU_ADJ_MV ? reading / 1000.0f : reading;
}

static bool start_measure(agent_request_t *r, json_t args) {
    static const char *const names[] = { "channels", "duration_ms", NULL };
    json_t list = json_get(args, "channels"), item;
    int duration = 20;
    uint32_t selected = 0;
    if (!check_names(r, args, "", names) || !arg_int(r, args, "", "duration_ms", 0, AGENT_MAX_WAIT_MS, &duration)) return false;
    if (list.start && json_type(list) != '[') return fail_value(r, "channels", NULL, "This must be a list of names", "[\"A1\", \"ADJ_MA\"]");
    for (json_iter_t iter = json_iter(list); json_next(&iter, NULL, &item);) {
        int channel = 0;
        while (channel < AGENT_CHANNELS && !(channel_available(channel) && json_equals(item, channel_names[channel]))) channel++;
        if (channel == AGENT_CHANNELS) {
            return fail_value(r, "channels", NULL, "There is no such channel on this board", PICOLAB_HAS_ADJ_RAIL
                              ? "D1 to D8, A1 to A4 (V), ADJ_V, ADJ_MA, 3V3_MA, 5V_MA" : "D1 to D8, A1 to A3 (V)");
        }
        selected |= 1u << channel;
    }
    if (!selected) {
        if (list.start) return fail_value(r, "channels", "Leave channels out to measure everything.", "The list is empty", "at least one name");
        for (int i = 0; i < AGENT_CHANNELS; i++) if (channel_available(i)) selected |= 1u << i;
    }
    memset(&r->work.measure, 0, sizeof(r->work.measure));
    r->work.measure.selected = selected;
    r->work.measure.duration_ms = (uint32_t)duration;
    r->work.measure.last_count = core_reading_count();
    return true;
}

static tool_result_t tool_measure(agent_request_t *r, json_t args) {
    if (r->stage == 0) {
        if (!start_measure(r, args)) return TOOL_FAILED;
        r->started_ms = core_now_ms();
        r->stage = 1;
    }
    if ((r->work.measure.selected >> CHANNEL_ANALOG) && core_capture_running()) {
        fail(r, 409, "in_use", "Ask the user to stop the scope or logic analyzer. Digital pins can still be measured.",
             "The scope or logic analyzer is running and uses the analog inputs");
        return TOOL_FAILED;
    }
    uint32_t count = core_reading_count(), samples = r->work.measure.samples;
    bool digital_only = !(r->work.measure.selected >> CHANNEL_ANALOG);
    if (digital_only || count != r->work.measure.last_count) {
        uint8_t levels = core_digital_levels();
        for (int i = 0; i < AGENT_CHANNELS; i++) {
            if (!(r->work.measure.selected & (1u << i))) continue;
            agent_channel_t *channel = &r->work.measure.channel[i];
            float value = channel_read(i, levels);
            if (samples == 0) channel->min = channel->max = channel->last = value;
            if (value < channel->min) channel->min = value;
            if (value > channel->max) channel->max = value;
            if (value != channel->last) channel->changes++;
            channel->last = value;
            channel->sum += value;
        }
        r->work.measure.samples = ++samples;
        r->work.measure.last_count = count;
    }
    if (!samples) {
        if (elapsed(r) < 500) return TOOL_BUSY;
        fail(r, 502, "hardware_error", NULL, "The analog converter does not answer");
        return TOOL_FAILED;
    }
    if (elapsed(r) < r->work.measure.duration_ms) return TOOL_BUSY;

    json_out_t *out = &r->reply;
    json_open(out, "channels", '{');
    for (int i = 0; i < AGENT_CHANNELS; i++) {
        if (!(r->work.measure.selected & (1u << i))) continue;
        const agent_channel_t *channel = &r->work.measure.channel[i];
        double average = channel->sum / samples;
        json_open(out, channel_names[i], '{');
        if (i < CHANNEL_ANALOG) {
            json_add_int(out, "level", (long)channel->last);
            json_add_fixed(out, "high_percent", average * 100.0, 1);
            json_add_int(out, "changes_seen", (long)channel->changes);
        } else {
            bool volts = i < CHANNEL_POWER || i - CHANNEL_POWER == PSU_ADJ_MV;
            json_add_fixed(out, "average", average, volts ? 3 : 1);
            json_add_fixed(out, "min", channel->min, 3);
            json_add_fixed(out, "max", channel->max, 3);
            json_add_string(out, "unit", volts ? "V" : "mA");
        }
        json_close(out, '}');
    }
    json_close(out, '}');
    json_add_int(out, "samples", (long)samples);
    json_add_int(out, "duration_ms", (long)elapsed(r));
    return TOOL_DONE;
}

/* i2c */

static bool arg_speed(agent_request_t *r, json_t args, uint32_t minimum, uint32_t maximum, uint32_t *speed) {
    int value = 0;
    if (!arg_int(r, args, "", "speed_hz", (int)minimum, (int)maximum, &value)) return false;
    *speed = (uint32_t)value;
    return true;
}

static bool i2c_address(agent_request_t *r, json_t args, int *address) {
    static const char hint[] = "Use the 7-bit address, without the read/write bit. Datasheets that give two addresses, such as 0x78 and 0x79, list it shifted left by one.";
    json_t item = json_get(args, "address");
    char text[8];
    double number = -1;
    if (json_type(item) == '0') {
        if (!json_number(item, &number)) number = -1;
    } else if (json_string(item, text, sizeof(text), NULL) && text[0] == '0' && (text[1] == 'x' || text[1] == 'X') && text[2]) {
        char *end;
        number = (double)strtol(text + 2, &end, 16);
        if (*end || hex_nibble(text[2]) < 0) number = -1;
    }
    if (number != floor(number) || number < 0x08 || number > 0x77) {
        return fail_value(r, "address", hint, item.start ? "This is not a usable device address" : "This action needs the device address", "\"0x08\" to \"0x77\"");
    }
    *address = (int)number;
    return true;
}

static bool i2c_failed(agent_request_t *r, i2c_result_t result, int address) {
    bool sda, scl;
    core_i2c_lines(&sda, &scl);
    if (!sda || !scl) {
        return fail(r, 502, "bus_stuck", "Check that the device has power, that SDA and SCL are not swapped or shorted to ground, and that there are pull-up resistors.",
                    "The I2C bus does not work: %s held low", !sda && !scl ? "SDA and SCL are" : !sda ? "SDA is" : "SCL is");
    }
    if (result == I2C_TIMEOUT) {
        return fail(r, 502, "bus_timeout", "Check the wiring and the pull-up resistors, or try a lower speed_hz such as 50000.", "The I2C transfer timed out");
    }
    if (result == I2C_NO_DATA_ACK) {
        return fail(r, 502, "no_ack", "The device exists but refused the data. It may be busy, or not accept this register or length.",
                    "Device 0x%02X stopped acknowledging during the data", address);
    }
    return fail(r, 502, "no_ack", CHECK_VTAR "Use the scan action to find the address. If nothing is found, check the power, ground, SDA and SCL connections.",
                "No device answers at address 0x%02X", address);
}

static tool_result_t tool_i2c(agent_request_t *r, json_t args) {
    static const char *const names[] = { "action", "address", "data", "read_length", "speed_hz", NULL };
    static const char *const actions[] = { "scan", "write", "read", "write_read", NULL };
    enum { SCAN, WRITE, READ, WRITE_READ };
    json_out_t *out = &r->reply;
    int action = -1, address = 0, read_length = 0;
    uint32_t speed;
    uint8_t tx[I2C_TRANSFER_MAX], rx[I2C_TRANSFER_MAX];
    size_t tx_length;
    if (!check_names(r, args, "", names) || !arg_word(r, args, "", "action", actions, &action)) return TOOL_FAILED;
    if (action < 0) {
        fail_value(r, "action", NULL, "Say what to do", "\"scan\", \"write\", \"read\", \"write_read\"");
        return TOOL_FAILED;
    }
    if (!arg_speed(r, args, I2C_MIN_BAUD_HZ, I2C_MAX_BAUD_HZ, &speed) ||
        !arg_hex(r, args, "data", tx, sizeof(tx), &tx_length) ||
        !arg_int(r, args, "", "read_length", 1, (int)I2C_TRANSFER_MAX, &read_length)) return TOOL_FAILED;
    if (action != SCAN && !i2c_address(r, args, &address)) return TOOL_FAILED;
    bool writes = action == WRITE || action == WRITE_READ, reads = action == READ || action == WRITE_READ;
    if (writes != (tx_length != 0)) {
        fail_value(r, "data", NULL, writes ? "This action needs bytes to send" : "This action sends no data", writes ? "1 to 128 bytes, such as \"00 1F\"" : "leave data out, or use action \"write_read\"");
        return TOOL_FAILED;
    }
    if (reads != (read_length != 0)) {
        fail_value(r, "read_length", NULL, reads ? "This action needs the number of bytes to read" : "This action reads no data", reads ? "whole number from 1 to 128" : "leave read_length out, or use action \"write_read\"");
        return TOOL_FAILED;
    }
    if (!port_free(r, PORT_I2C)) return TOOL_FAILED;

    if (action == SCAN) {
        uint8_t found[I2C_SCAN_MAX_DEVICES];
        int count;
        i2c_result_t result = core_i2c_scan(speed, found, &count);
        if (result != I2C_OK) {
            i2c_failed(r, result, 0);
            return TOOL_FAILED;
        }
        json_open(out, "found", '[');
        for (int i = 0; i < count; i++) {
            char text[8];
            snprintf(text, sizeof(text), "0x%02X", found[i]);
            json_add_string(out, NULL, text);
        }
        json_close(out, ']');
        if (!count) json_add_string(out, "hint", "No device answered. " CHECK_VTAR "Check the device's power and ground, and that SDA and SCL are not swapped.");
        return TOOL_DONE;
    }
    i2c_result_t result = core_i2c_transfer(speed, (uint8_t)address, tx, tx_length, rx, (size_t)read_length);
    if (result != I2C_OK) {
        i2c_failed(r, result, address);
        return TOOL_FAILED;
    }
    if (tx_length) json_add_int(out, "bytes_written", (long)tx_length);
    if (read_length) add_hex(out, "data", rx, (size_t)read_length);
    return TOOL_DONE;
}

/* spi */

static tool_result_t tool_spi(agent_request_t *r, json_t args) {
    static const char *const names[] = { "data", "read_length", "full_duplex", "speed_hz", "mode", "cs", "pad", NULL };
    json_out_t *out = &r->reply;
    int read_length = 0, full_duplex = 0, mode = 0, pad = 0, cs = -1;
    uint32_t speed;
    uint8_t tx[TRANSFER_TX_MAX], sent_rx[TRANSFER_TX_MAX], rx[TRANSFER_RX_MAX];
    size_t tx_length;
    json_t cs_name = json_get(args, "cs");
    if (!check_names(r, args, "", names) || !arg_hex(r, args, "data", tx, sizeof(tx), &tx_length) ||
        !arg_int(r, args, "", "read_length", 0, (int)TRANSFER_RX_MAX, &read_length) ||
        !arg_bool(r, args, "full_duplex", &full_duplex) || !arg_int(r, args, "", "mode", 0, 3, &mode) ||
        !arg_int(r, args, "", "pad", 0, 255, &pad) || !arg_speed(r, args, SPI_MIN_BAUD_HZ, SPI_MAX_BAUD_HZ, &speed)) return TOOL_FAILED;
    if (cs_name.start && !json_equals(cs_name, "CS")) {
        cs = pin_index(cs_name);
        if (cs < 0) {
            fail_value(r, "cs", NULL, "This must be the chip select pin", "\"CS\" (default), \"D1\" to \"D8\"");
            return TOOL_FAILED;
        }
        if (!pin_usable(r, cs, "cs")) return TOOL_FAILED;
    }
    if (!tx_length && !read_length) {
        fail(r, 400, "missing_field", NULL, "Give data to send, read_length, or both");
        return TOOL_FAILED;
    }
    if (!port_free(r, PORT_SPI)) return TOOL_FAILED;

    core_spi_transfer(speed, mode, cs, tx, tx_length, full_duplex ? sent_rx : NULL, (uint8_t)pad, rx, (size_t)read_length);
    if (cs >= 0) agent_watch_own(1u << cs); // It stays high afterwards
    if (tx_length) json_add_int(out, "bytes_written", (long)tx_length);
    if (tx_length && full_duplex) add_hex(out, "received_while_sending", sent_rx, tx_length);
    if (read_length) {
        bool constant = rx[0] == 0x00 || rx[0] == 0xFF;
        for (int i = 1; i < read_length; i++) constant &= rx[i] == rx[0];
        add_hex(out, "data", rx, (size_t)read_length);
        if (constant) json_add_string(out, "hint", "Every byte is the same. If that is unexpected, no device may be answering. " CHECK_VTAR "Check power, MISO, chip select and the SPI mode.");
    }
    return TOOL_DONE;
}

/* uart */

#define UART_QUIET_MS 100

// Copies unread bytes. The interrupt may add more at any time, but not overtake them this quickly.
static size_t uart_copy(uint32_t from, uint8_t *out, size_t length) {
    for (size_t i = 0; i < length; i++) out[i] = core_uart_byte(from + (uint32_t)i);
    return length;
}

static bool uart_text(const uint8_t *data, size_t length) {
    for (size_t i = 0; i < length;) {
        size_t size = utf8_character((const char *)data + i, length - i);
        bool control = data[i] < 0x20 && data[i] != '\n' && data[i] != '\r' && data[i] != '\t' && data[i] != 0x1B && data[i] != '\b';
        if (!size || control) return false;
        i += size;
    }
    return true;
}

static bool start_uart(agent_request_t *r, json_t args) {
    static const char *const names[] = { "send", "send_hex", "wait_for", "timeout_ms", "baud", "clear", "max_bytes", NULL };
    int timeout = -1, baud = 0, clear = -1, max_bytes = 1024;
    size_t send_length = 0;
    json_t send = json_get(args, "send"), send_hex = json_get(args, "send_hex"), wait_for = json_get(args, "wait_for");
    if (!check_names(r, args, "", names) || !arg_int(r, args, "", "timeout_ms", 0, AGENT_MAX_WAIT_MS, &timeout) ||
        !arg_int(r, args, "", "baud", (int)UART_MIN_BAUD_HZ, (int)UART_MAX_BAUD_HZ, &baud) || !arg_bool(r, args, "clear", &clear) ||
        !arg_int(r, args, "", "max_bytes", 1, (int)AGENT_UART_MAX_REPLY, &max_bytes)) return false;
    memset(&r->work.uart, 0, sizeof(r->work.uart));
    if (wait_for.start && (!json_string(wait_for, r->work.uart.wait_for, sizeof(r->work.uart.wait_for), &r->work.uart.wait_length) || !r->work.uart.wait_length)) {
        return fail_value(r, "wait_for", NULL, "This must be the text to wait for", "1 to %u bytes of text", (unsigned)sizeof(r->work.uart.wait_for) - 1);
    }
    if (send.start && send_hex.start) return fail_value(r, "send_hex", NULL, "Text and bytes cannot be sent together", "either send or send_hex");
    if (!port_free(r, PORT_UART)) return false;
    if (uart_owner) return fail(r, 409, "busy", "Wait for the other request to finish.", "Another request is using the UART");

    uint8_t *data = send.start || send_hex.start ? malloc(AGENT_UART_MAX_SEND + 1) : NULL;
    if ((send.start || send_hex.start) && !data) return fail(r, 503, "out_of_memory", "Try again.", "Not enough free memory");
    bool valid = true;
    if (send.start && !json_string(send, (char *)data, AGENT_UART_MAX_SEND + 1, &send_length)) {
        valid = fail_value(r, "send", "Send longer data in parts.", "This must be a text that is not too long", "up to %u bytes of text", AGENT_UART_MAX_SEND);
    } else if (send_hex.start) {
        valid = arg_hex(r, args, "send_hex", data, AGENT_UART_MAX_SEND, &send_length);
    }
    if (valid) {
        uint32_t rate = baud ? (uint32_t)baud : core_uart_baud();
        r->work.uart.transmit_ms = (uint32_t)(send_length * 10000u / rate) + 1u;
        r->work.uart.timeout_ms = timeout >= 0 ? (uint32_t)timeout : r->work.uart.wait_length ? 1000u : send_length ? 500u : 0u;
        if (r->work.uart.transmit_ms + r->work.uart.timeout_ms > AGENT_MAX_WAIT_MS + 1000u) {
            valid = fail_value(r, "send", "Send it in parts, or use a shorter timeout_ms.", "Sending this takes too long at the current baud rate", "sending time plus timeout_ms up to 6 s");
        }
    }
    if (valid && baud && !core_uart_set_baud((uint32_t)baud)) {
        valid = fail(r, 409, "busy", "Try again in a moment.", "The baud rate cannot change while data is being sent");
    }
    if (valid) {
        // Old text could match wait_for, so it is dropped before sending unless the caller keeps it
        uint32_t unread = uart_unread();
        if (clear == 1 || (clear < 0 && send_length)) {
            r->work.uart.discarded = unread;
            uart_read_position += unread;
        }
        r->work.uart.start = r->work.uart.scanned = r->work.uart.last_seen = uart_read_position;
        r->work.uart.last_seen_ms = core_now_ms();
        r->work.uart.max_bytes = (uint32_t)max_bytes;
        r->work.uart.sent = send_length != 0;
        if (send_length && !core_uart_send(data, send_length)) {
            valid = fail(r, 409, "busy", "Try again in a moment.", "The send buffer is full, because other data is still being sent");
        }
    }
    free(data);
    if (valid) uart_owner = r;
    return valid;
}

static bool uart_match(agent_request_t *r, uint32_t received, uint32_t *end) {
    size_t length = r->work.uart.wait_length;
    if (!length) return false;
    while (received - r->work.uart.scanned >= length) {
        size_t i = 0;
        while (i < length && core_uart_byte(r->work.uart.scanned + (uint32_t)i) == (uint8_t)r->work.uart.wait_for[i]) i++;
        if (i == length) {
            *end = r->work.uart.scanned + (uint32_t)length;
            return true;
        }
        r->work.uart.scanned++;
    }
    return false;
}

static tool_result_t tool_uart(agent_request_t *r, json_t args) {
    if (r->stage == 0) {
        if (!start_uart(r, args)) return TOOL_FAILED;
        r->started_ms = core_now_ms();
        r->stage = 1;
    }
    uart_unread(); // Moves on if the oldest bytes were overwritten
    if ((int32_t)(uart_read_position - r->work.uart.scanned) > 0) r->work.uart.scanned = uart_read_position;
    uint32_t received = core_uart_received(), end = received;
    if (received != r->work.uart.last_seen) {
        r->work.uart.last_seen = received;
        r->work.uart.last_seen_ms = core_now_ms();
    }
    bool matched = uart_match(r, received, &end);
    if (!matched) {
        bool timed_out = elapsed(r) >= r->work.uart.timeout_ms + (r->work.uart.sent ? r->work.uart.transmit_ms : 0);
        // Without a text to wait for, the reply is complete when the line falls silent
        bool quiet = !r->work.uart.wait_length && received != uart_read_position && core_now_ms() - r->work.uart.last_seen_ms >= UART_QUIET_MS;
        bool full = !r->work.uart.wait_length && received - uart_read_position >= r->work.uart.max_bytes;
        if (!timed_out && !quiet && !full) return TOOL_BUSY;
    }

    json_out_t *out = &r->reply;
    uint32_t available = end - uart_read_position, omitted = 0;
    if (available > r->work.uart.max_bytes) {
        if (r->work.uart.wait_length && matched) {
            omitted = available - r->work.uart.max_bytes; // The end holds the text waited for
            uart_read_position += omitted;
        }
        available = r->work.uart.max_bytes;
    }
    uint8_t *data = malloc(available + 1);
    if (!data) {
        fail(r, 503, "out_of_memory", "Try again with a smaller max_bytes.", "Not enough free memory");
        return TOOL_FAILED;
    }
    uart_copy(uart_read_position, data, available);
    // A character cut in half at the end stays unread until the rest arrives
    size_t length = available;
    for (size_t cut = 1; cut <= 3 && cut < available && !matched; cut++) {
        uint8_t lead = data[available - cut];
        if ((lead & 0xC0) == 0x80) continue;
        size_t size = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC2 ? 2 : 1;
        if (size > cut && uart_text(data, available - cut)) length = available - cut;
        break;
    }
    uart_read_position += (uint32_t)length;

    if (r->work.uart.wait_length) json_add_bool(out, "matched", matched);
    json_add_int(out, "bytes", (long)length);
    if (uart_text(data, length)) json_add_text(out, "text", (const char *)data, length);
    else add_hex(out, "hex", data, length);
    free(data);
    uint32_t remaining = core_uart_received() - uart_read_position;
    if (remaining) json_add_int(out, "unread_bytes", (long)remaining);
    if (omitted) json_add_int(out, "omitted_bytes", (long)omitted);
    if (r->work.uart.discarded) json_add_int(out, "discarded_old_bytes", (long)r->work.uart.discarded);
    if (uart_lost_bytes) json_add_int(out, "lost_bytes", (long)uart_lost_bytes);
    uart_lost_bytes = 0;
    json_add_int(out, "baud", (long)core_uart_baud());
    if (!length && r->work.uart.timeout_ms) {
        json_add_string(out, "hint", "Nothing was received. " CHECK_VTAR "Check that the device is on, that its TX goes to RX and its RX to TX, and the baud rate.");
    }
    return TOOL_DONE;
}

/* make_safe */

static tool_result_t tool_make_safe(agent_request_t *r, json_t args) {
    static const char *const names[] = { NULL };
    json_out_t *out = &r->reply;
    uint32_t changed = 0, reserved = core_reserved_ports();
    if (!check_names(r, args, "", names)) return TOOL_FAILED;
    for (int i = 0; i < NUM_PINS && !(reserved & PORT_GPIO); i++) {
        if (!(limits.allowed_pins & (1u << i)) || core_pin_probe_owned(i)) continue;
        core_pin_input(i);
        changed |= 1u << i;
    }
    if (PICOLAB_HAS_ADJ_RAIL && !(reserved & PORT_POWER) && !psu_set_rail_state("adj", false)) {
        power_failed(r);
        return TOOL_FAILED;
    }
    add_pin_list(out, "pins_set_to_input", changed);
    if (PICOLAB_HAS_ADJ_RAIL) json_add_bool(out, "adj_off", !(reserved & PORT_POWER));
    if (changed != ALL_PINS || (reserved & PORT_POWER)) {
        json_add_string(out, "note", "What is missing here was left alone, because it is reserved by a browser script or the debug probe, or not allowed for agents.");
    }
    return TOOL_DONE;
}

/* limits, for the web page only */

static tool_result_t tool_limits(agent_request_t *r, json_t args) {
    static const char *const names[] = { "max_voltage", "max_current_ma", "allowed_pins", "auto_off_minutes", NULL };
    agent_limits_t changed = limits;
    json_t voltage = json_get(args, "max_voltage"), pins = json_get(args, "allowed_pins"), item;
    double volts;
    if (!check_names(r, args, "", names) || !arg_int(r, args, "", "max_current_ma", 50, PAGE_CURRENT_MAX_MA, &changed.max_current_ma) ||
        !arg_int(r, args, "", "auto_off_minutes", 0, AUTO_OFF_MAX_MINUTES, &changed.auto_off_minutes)) return TOOL_FAILED;
    if (changed.max_current_ma % 50) {
        fail_value(r, "max_current_ma", NULL, "The current limit has steps of 50 mA", "50 to %d mA in steps of 50", PAGE_CURRENT_MAX_MA);
        return TOOL_FAILED;
    }
    if (voltage.start) {
        if (!json_number(voltage, &volts) || !psu_adj_voltage_valid((float)volts)) {
            fail_value(r, "max_voltage", NULL, "This voltage is not possible", "%.1f to %.1f V", PICOLAB_RAIL_VOUT_MIN_MV / 1000.0, PICOLAB_RAIL_VOUT_MAX_MV / 1000.0);
            return TOOL_FAILED;
        }
        changed.max_millivolts = (int)lround(volts * 1000.0);
    }
    if (pins.start) {
        changed.allowed_pins = 0;
        if (json_type(pins) != '[') {
            fail_value(r, "allowed_pins", NULL, "This must be a list of pins", "[\"D1\", ...]");
            return TOOL_FAILED;
        }
        for (json_iter_t iter = json_iter(pins); json_next(&iter, NULL, &item);) {
            int pin = pin_index(item);
            if (pin < 0) {
                fail_value(r, "allowed_pins", NULL, "There is no such pin", "\"D1\" to \"D8\"");
                return TOOL_FAILED;
            }
            changed.allowed_pins |= (uint8_t)(1u << pin);
        }
    }
    if (!limits_save(&changed)) {
        fail(r, 502, "hardware_error", "Nothing was changed.", "The limits could not be stored");
        return TOOL_FAILED;
    }
    limits = changed;
    add_limits(&r->reply);
    return TOOL_DONE;
}

/* activity and stop, for the web page only */

static tool_result_t tool_activity(agent_request_t *r, json_t args) {
    static const char *const names[] = { NULL };
    if (!check_names(r, args, "", names)) return TOOL_FAILED;
    agent_watch_describe(&r->reply);
    return TOOL_DONE;
}

static tool_result_t tool_stop(agent_request_t *r, json_t args) {
    static const char *const names[] = { "stopped", NULL };
    int stop = -1;
    if (!check_names(r, args, "", names) || !arg_bool(r, args, "stopped", &stop)) return TOOL_FAILED;
    if (stop < 0) {
        fail_value(r, "stopped", NULL, "Say whether agents are stopped", "true, false");
        return TOOL_FAILED;
    }
    if (!agent_watch_stop(stop == 1)) {
        fail(r, 502, "hardware_error", "Check the output before touching the circuit. The board keeps trying.",
             "Agents are stopped, but the voltage regulator did not confirm that ADJ is off");
        return TOOL_FAILED;
    }
    agent_watch_describe(&r->reply);
    return TOOL_DONE;
}

static const agent_tool_t tools[] = {
    { "get_state", tool_get_state, TOOL_READS }, { "configure_pins", tool_configure_pins, TOOL_CHANGES },
    { "set_power", tool_set_power, TOOL_CHANGES }, { "measure", tool_measure, TOOL_READS },
    { "i2c", tool_i2c, TOOL_CHANGES }, { "spi", tool_spi, TOOL_CHANGES }, { "uart", tool_uart, TOOL_CHANGES },
    { "make_safe", tool_make_safe, TOOL_READS }, // Always possible
    // Not listed for agents
    { "limits", tool_limits, TOOL_FOR_PAGE }, { "activity", tool_activity, TOOL_FOR_PAGE }, { "stop", tool_stop, TOOL_FOR_PAGE }
};

// The page also reads the state. Anything else is done by an agent, whatever its headers say.
static bool called_by_page(const agent_request_t *r) {
    return r->from_page && (r->active->kind == TOOL_FOR_PAGE || r->active->run == tool_get_state);
}

static bool may_run(agent_request_t *r) {
    if (r->active->kind == TOOL_FOR_PAGE && !r->from_page) {
        return fail(r, 403, "not_allowed", "Ask the user to do this on the web page.", "Only the user can do this");
    }
    if (r->active->kind == TOOL_CHANGES && agent_watch_stopped()) {
        return fail(r, 403, "stopped_by_user", "Do not try again. Tell the user, who can allow agents again on the web page under AI Agents. "
                                               "get_state, measure and make_safe still work.", "The user pressed Stop, so nothing was done");
    }
    return true;
}

static const agent_tool_t *find_tool(const char *name) {
    for (size_t i = 0; i < sizeof(tools) / sizeof(tools[0]); i++) {
        if (strcmp(tools[i].name, name) == 0) return &tools[i];
    }
    return NULL;
}

static void add_error(agent_request_t *r) {
    json_out_t *out = &r->reply;
    json_open(out, "error", '{');
    json_add_string(out, "code", r->error.code);
    json_add_string(out, "message", r->error.message);
    if (r->error.field[0]) json_add_string(out, "field", r->error.field);
    if (r->error.allowed[0]) json_add_string(out, "allowed", r->error.allowed);
    if (r->error.hint) json_add_string(out, "hint", r->error.hint);
    json_close(out, '}');
}

static bool finish_plain_error(agent_request_t *r) {
    r->reply.length = r->reply_start;
    json_raw(&r->reply, "{\"ok\":false", 11);
    add_error(r);
    if (r->active && !called_by_page(r)) agent_watch_add_notice(&r->reply);
    json_close(&r->reply, '}');
    r->status = r->error.status;
    return true;
}

/* MCP. The current protocol is stateless; clients that begin with initialize use the older one. */

#define MCP_MODERN "2026-07-28"
#define MCP_META "io.modelcontextprotocol/"
static const char *const mcp_legacy_versions[] = { "2025-11-25", "2025-06-18", "2025-03-26" };
static const char mcp_instructions[] =
    "Pico.Lab is a USB lab tool wired to the user's circuit. Its tools act on real hardware at once. "
    "Start with get_state: it shows every pin, the power supply, the buses and the limits set by the user. "
    "D1 to D8 are digital pins, A1 to A4 analog inputs, ADJ the adjustable supply. I2C, SPI and UART have their own pins. "
    LOGIC_LEVEL_TEXT " "
    "Before powering a circuit or driving a pin, make sure the voltage and level suit the parts connected to it; ask the user if you do not know. "
    "Read the results: they report what was measured, not only what was requested. "
    "Use make_safe when you are done, unless the user wants the outputs to stay on. "
    "If no tool is called for auto_off_minutes (see limits in get_state, 0 = never), the outputs you switched on go off by themselves; "
    "the next reply then has a notice. Only the user can change this time.";

static void mcp_begin(agent_request_t *r) {
    r->reply.length = r->reply_start;
    r->reply.nested = false;
    json_raw(&r->reply, "{\"jsonrpc\":\"2.0\"", 16);
    if (r->id.start) json_add_value(&r->reply, "id", r->id.start, (size_t)(r->id.end - r->id.start));
    else json_add_null(&r->reply, "id");
}

static bool mcp_error(agent_request_t *r, int status, int code, const char *message, const char *data) {
    mcp_begin(r);
    json_open(&r->reply, "error", '{');
    json_add_int(&r->reply, "code", code);
    json_add_string(&r->reply, "message", message);
    if (data) json_add_value(&r->reply, "data", data, strlen(data));
    json_close(&r->reply, '}');
    json_close(&r->reply, '}');
    r->status = status;
    return true;
}

static void mcp_begin_result(agent_request_t *r) {
    mcp_begin(r);
    json_open(&r->reply, "result", '{');
    if (r->modern) json_add_string(&r->reply, "resultType", "complete");
}

static bool mcp_finish_result(agent_request_t *r) {
    json_close(&r->reply, '}');
    json_close(&r->reply, '}');
    r->status = 200;
    return true;
}

static void mcp_server_info(json_out_t *out, const char *key) {
    core_info_t info;
    core_info(&info);
    json_open(out, key, '{');
    json_add_string(out, "name", "picolab");
    json_add_string(out, "title", "Pico.Lab");
    json_add_string(out, "version", info.version);
    json_close(out, '}');
}

static void mcp_begin_text(agent_request_t *r, bool ok) {
    r->reply.length = r->reply_tool_start;
    r->reply.nested = false;
    json_open(&r->reply, "content", '[');
    json_open(&r->reply, NULL, '{');
    json_add_string(&r->reply, "type", "text");
    json_raw(&r->reply, ",\"text\":\"{", 10);
    r->reply.nested = true;
    json_add_bool(&r->reply, "ok", ok);
}

static bool mcp_finish_text(agent_request_t *r, bool ok) {
    json_close(&r->reply, '}');
    r->reply.nested = false;
    json_raw(&r->reply, "\"}]", 3);
    json_add_bool(&r->reply, "isError", !ok);
    return mcp_finish_result(r);
}

static bool header_equals(const char *header, json_t value) {
    static const char prefix[] = "=?base64?";
    char text[128];
    size_t length = strlen(header);
    if (length < sizeof(prefix) + 1 || strncmp(header, prefix, sizeof(prefix) - 1) != 0 || strcmp(header + length - 2, "?=") != 0) {
        return json_equals(value, header);
    }
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t bits = 0;
    int count = 0;
    size_t used = 0;
    for (const char *p = header + sizeof(prefix) - 1; *p && *p != '=' && *p != '?'; p++) {
        const char *digit = strchr(digits, *p);
        if (!digit) return false;
        bits = bits << 6 | (uint32_t)(digit - digits);
        count += 6;
        if (count >= 8) {
            count -= 8;
            if (used >= sizeof(text) - 1) return false;
            text[used++] = (char)(bits >> count);
        }
    }
    text[used] = '\0';
    return json_equals(value, text);
}

static bool legacy_version(json_t version, const char **found) {
    for (size_t i = 0; i < sizeof(mcp_legacy_versions) / sizeof(mcp_legacy_versions[0]); i++) {
        if (json_equals(version, mcp_legacy_versions[i])) {
            *found = mcp_legacy_versions[i];
            return true;
        }
    }
    return false;
}

static bool mcp_unsupported(agent_request_t *r, const char *requested) {
    char data[120];
    json_out_t out = { 0 };
    json_open(&out, NULL, '{');
    json_open(&out, "supported", '[');
    json_add_string(&out, NULL, MCP_MODERN);
    json_close(&out, ']');
    json_add_string(&out, "requested", requested);
    json_close(&out, '}');
    snprintf(data, sizeof(data), "%.*s", out.failed ? 4 : (int)out.length, out.failed ? "null" : out.data);
    json_out_free(&out);
    return mcp_error(r, 400, -32022, "Unsupported protocol version", data);
}

// Checks the parts that every request of the current protocol carries
static bool mcp_check_modern(agent_request_t *r, json_t meta, json_t version, json_t method, json_t params) {
    char text[32] = "";
    if (json_type(version) != '"' || json_type(json_get(meta, MCP_META "clientCapabilities")) != '{') {
        mcp_error(r, 400, -32602, "Invalid params: _meta needs " MCP_META "protocolVersion and " MCP_META "clientCapabilities", NULL);
        return false;
    }
    const char *header = r->headers[AGENT_HEADER_VERSION];
    if (!header || !json_equals(version, header)) {
        mcp_error(r, 400, -32020, "The MCP-Protocol-Version header does not match the request", NULL);
        return false;
    }
    if (!json_equals(version, MCP_MODERN)) {
        json_string(version, text, sizeof(text), NULL);
        mcp_unsupported(r, text);
        return false;
    }
    header = r->headers[AGENT_HEADER_METHOD];
    if (!header || !json_equals(method, header)) {
        mcp_error(r, 400, -32020, "The Mcp-Method header does not match the request", NULL);
        return false;
    }
    header = r->headers[AGENT_HEADER_NAME];
    if (json_equals(method, "tools/call") && (!header || !header_equals(header, json_get(params, "name")))) {
        mcp_error(r, 400, -32020, "The Mcp-Name header does not match the request", NULL);
        return false;
    }
    return true;
}

static bool mcp_discover(agent_request_t *r) {
    json_out_t *out = &r->reply;
    mcp_begin_result(r);
    json_open(out, "supportedVersions", '[');
    json_add_string(out, NULL, MCP_MODERN);
    json_close(out, ']');
    json_open(out, "capabilities", '{');
    json_open(out, "tools", '{');
    json_close(out, '}');
    json_close(out, '}');
    json_add_string(out, "instructions", mcp_instructions);
    json_add_int(out, "ttlMs", 300000);
    json_add_string(out, "cacheScope", "public");
    json_open(out, "_meta", '{');
    mcp_server_info(out, MCP_META "serverInfo");
    json_close(out, '}');
    return mcp_finish_result(r);
}

static bool mcp_initialize(agent_request_t *r, json_t params) {
    const char *version = mcp_legacy_versions[0];
    json_out_t *out = &r->reply;
    legacy_version(json_get(params, "protocolVersion"), &version);
    mcp_begin_result(r);
    json_add_string(out, "protocolVersion", version);
    json_open(out, "capabilities", '{');
    json_open(out, "tools", '{');
    json_close(out, '}');
    json_close(out, '}');
    mcp_server_info(out, "serverInfo");
    json_add_string(out, "instructions", mcp_instructions);
    return mcp_finish_result(r);
}

static bool mcp_list_tools(agent_request_t *r) {
    size_t length;
    json_t root, list;
    const char *text = agent_tools_json(&length);
    if (!text || !json_parse(text, length, &root)) return mcp_error(r, 500, -32603, "The tool list is damaged", NULL);
    list = json_get(root, "tools");
    length = (size_t)(list.end - list.start);
    json_out_reserve(&r->reply, r->reply.length + length + 320); // One allocation instead of growing
    mcp_begin_result(r);
    json_add_value(&r->reply, "tools", list.start, length);
    if (r->modern) {
        json_add_int(&r->reply, "ttlMs", 300000);
        json_add_string(&r->reply, "cacheScope", "public");
    }
    return mcp_finish_result(r);
}

static bool start_mcp(agent_request_t *r) {
    json_t root, version, params;
    json_t none = { NULL, NULL };
    r->id = none;
    if (!json_parse(r->body, r->body_length, &root)) return mcp_error(r, 400, -32700, "Parse error: the body is not valid JSON", NULL);
    json_t method = json_get(root, "method");
    json_t id = json_get(root, "id");
    if (json_type(root) != '{' || !json_equals(json_get(root, "jsonrpc"), "2.0") || json_type(method) != '"' ||
        (id.start && json_type(id) != '"' && json_type(id) != '0')) {
        return mcp_error(r, 400, -32600, json_type(root) == '[' ? "Batches are not supported" : "Invalid request", NULL);
    }
    if (!id.start) { // A notification, there is nothing to answer
        r->reply.length = r->reply_start;
        r->status = 202;
        return true;
    }
    r->id = id;
    params = json_get(root, "params");
    json_t meta = json_get(params, "_meta");
    version = json_get(meta, MCP_META "protocolVersion");
    const char *header = r->headers[AGENT_HEADER_VERSION];
    r->modern = version.start || (header && strcmp(header, MCP_MODERN) == 0) || json_equals(method, "server/discover");
    if (r->modern) {
        if (!mcp_check_modern(r, meta, version, method, params)) return true;
        if (json_equals(method, "server/discover")) return mcp_discover(r);
    } else {
        bool known = !header;
        for (size_t i = 0; header && i < sizeof(mcp_legacy_versions) / sizeof(mcp_legacy_versions[0]); i++) {
            known |= strcmp(header, mcp_legacy_versions[i]) == 0;
        }
        if (json_equals(method, "initialize")) return mcp_initialize(r, params);
        if (!known) return mcp_unsupported(r, strlen(header) < 32 ? header : "?");
        if (json_equals(method, "ping")) {
            mcp_begin_result(r);
            return mcp_finish_result(r);
        }
    }
    if (json_equals(method, "tools/list")) return mcp_list_tools(r);
    if (!json_equals(method, "tools/call")) return mcp_error(r, r->modern ? 404 : 200, -32601, "Method not found", NULL);

    char name[24], message[64];
    r->arguments = json_get(params, "arguments");
    if (json_string(json_get(params, "name"), name, sizeof(name), NULL)) r->active = find_tool(name);
    else snprintf(name, sizeof(name), "?");
    if (r->active && r->active->kind == TOOL_FOR_PAGE) r->active = NULL;
    if (!r->active) {
        snprintf(message, sizeof(message), "Unknown tool: %s", name);
        return mcp_error(r, 200, -32602, message, NULL);
    }
    mcp_begin_result(r);
    r->reply_tool_start = r->reply.length;
    mcp_begin_text(r, true);
    return false;
}

static bool start_plain(agent_request_t *r) {
    r->active = find_tool(r->tool);
    if (!r->active) {
        fail(r, 404, "unknown_command", "GET /api/v1 describes all commands.", "There is no command \"%s\"", r->tool);
        size_t used = 0;
        for (size_t i = 0; tools[i].kind != TOOL_FOR_PAGE; i++) {
            used += (size_t)snprintf(r->error.allowed + used, sizeof(r->error.allowed) - used, i ? ", %s" : "%s", tools[i].name);
        }
        return finish_plain_error(r);
    }
    if (r->body && !json_parse(r->body, r->body_length, &r->arguments)) {
        fail(r, 400, "invalid_json", "Send one JSON object, or {} if there is nothing to set.", "The request body is not valid JSON");
        return finish_plain_error(r);
    }
    json_raw(&r->reply, "{\"ok\":true", 10);
    return false;
}

bool agent_poll(agent_request_t *r) {
    if (!r->active) {
        r->reply_start = r->reply.length;
        r->started_ms = core_now_ms();
        if (r->mcp ? start_mcp(r) : start_plain(r)) return true;
        r->allowed = may_run(r);
    }
    bool by_agent = !called_by_page(r);
    if (by_agent) agent_watch_called();
    tool_result_t result = r->allowed ? r->active->run(r, r->arguments) : TOOL_FAILED;
    if (result == TOOL_BUSY) return false;
    if (by_agent) {
        agent_watch_log(r->mcp, r->active->name, r->arguments.start, (size_t)(r->arguments.end - r->arguments.start),
                        result == TOOL_FAILED ? r->error.code : NULL);
    }
    if (uart_owner == r) uart_owner = NULL;
    if (power_owner == r) power_owner = NULL;
    if (!r->mcp) {
        if (result == TOOL_FAILED) return finish_plain_error(r);
        if (by_agent) agent_watch_add_notice(&r->reply);
        json_close(&r->reply, '}');
        r->status = 200;
        return true;
    }
    if (result == TOOL_FAILED) {
        mcp_begin_text(r, false);
        add_error(r);
    }
    agent_watch_add_notice(&r->reply);
    return mcp_finish_text(r, result == TOOL_DONE);
}

void agent_task(void) { agent_watch_task(limits.auto_off_minutes, core_reserved_ports()); }

void agent_release(agent_request_t *r) {
    if (uart_owner == r) uart_owner = NULL;
    if (power_owner == r) power_owner = NULL;
    json_out_free(&r->reply);
}

void agent_describe(json_out_t *out) {
    size_t length;
    json_t root, list = { NULL, NULL };
    const char *text = agent_tools_json(&length);
    if (text && json_parse(text, length, &root)) list = json_get(root, "tools");
    length = (size_t)(list.end - list.start);
    json_out_reserve(out, out->length + length + 1800);
    json_open(out, NULL, '{');
    json_add_string(out, "about", mcp_instructions);
    json_add_string(out, "usage", "POST /api/v1/<tool name> with a JSON object of arguments, {} if there are none. get_state also works with GET. "
                                  "The reply is {\"ok\":true,...} or {\"ok\":false,\"error\":{code,message,field,allowed,hint}}.");
    json_add_string(out, "mcp", "The same tools are available from the MCP server at /mcp (Streamable HTTP).");
    if (list.start) json_add_value(out, "tools", list.start, length);
    json_close(out, '}');
}
