#include "agent_watch.h"

#include <stdio.h>
#include <string.h>

#include "board_core.h"

#define PIN_BITS ((1u << PICOLAB_NUM_DIGITAL_PINS) - 1u)
#define RETRY_MS 5000u // After the supply did not answer

#if PICO_RP2040
#define LOG_ENTRIES 8u
#define LOG_ARGUMENTS 64u
#else
#define LOG_ENTRIES 24u
#define LOG_ARGUMENTS 120u
#endif

typedef struct {
    uint32_t time_ms;
    uint32_t outputs;     // Switched off by the board, when there is no tool
    const char *tool;
    const char *error;
    const char *by;
    uint16_t count;       // The same call several times in a row
    bool cut;
    char arguments[LOG_ARGUMENTS];
} log_entry_t;

static log_entry_t entries[LOG_ENTRIES];
static uint32_t entry_count; // Of all time
static uint32_t changes;
static uint32_t owned;
static bool called, stopped;
static uint32_t called_ms;
static bool power_failed;
static uint32_t power_failed_ms;

static struct {
    uint32_t outputs;
    int minutes; // 0 if the user stopped the agents
} notice;

/* Outputs */

static void release(uint32_t outputs) {
    if (owned & outputs) changes++;
    owned &= ~outputs;
}

void agent_pin_changed(int pin) {
    if (pin >= 0 && pin < PICOLAB_NUM_DIGITAL_PINS) release(1u << pin);
}

void agent_power_changed(void) { release(AGENT_POWER_BIT); }

void agent_watch_own(uint32_t outputs) {
    if (outputs & ~owned) changes++;
    owned |= outputs;
}

uint32_t agent_watch_outputs(void) { return owned; }

void agent_watch_add_outputs(json_out_t *out, const char *key, uint32_t outputs) {
    char name[3] = "D1";
    json_open(out, key, '[');
    for (int i = 0; i < PICOLAB_NUM_DIGITAL_PINS; i++) {
        name[1] = (char)('1' + i);
        if (outputs & (1u << i)) json_add_string(out, NULL, name);
    }
    if (outputs & AGENT_POWER_BIT) json_add_string(out, NULL, "ADJ");
    json_close(out, ']');
}

static log_entry_t *add_entry(const char *by) {
    log_entry_t *entry = &entries[entry_count++ % LOG_ENTRIES];
    memset(entry, 0, sizeof(*entry));
    entry->time_ms = core_now_ms();
    entry->by = by;
    entry->count = 1;
    changes++;
    return entry;
}

// Returns what is off now. The supply stays with the agents if it does not answer.
static uint32_t switch_off(uint32_t outputs) {
    outputs &= owned;
    for (int i = 0; i < PICOLAB_NUM_DIGITAL_PINS; i++) {
        if (!(outputs & (1u << i))) continue;
        if (core_pin_probe_owned(i)) { // The debugger drives it now
            release(1u << i);
            outputs &= ~(1u << i);
        } else {
            core_pin_input(i);
        }
    }
    release(outputs & PIN_BITS);
    if (outputs & AGENT_POWER_BIT) {
        if (psu_set_rail_state("adj", false)) {
            release(AGENT_POWER_BIT);
            power_failed = false;
        } else {
            agent_watch_own(AGENT_POWER_BIT);
            outputs &= ~AGENT_POWER_BIT;
            if (!power_failed) add_entry("board")->error = "power_not_confirmed";
            power_failed = true;
            power_failed_ms = core_now_ms();
        }
    }
    return outputs;
}

static void remember(uint32_t outputs, int minutes) {
    if (!outputs) return;
    // An earlier notice that nobody has read yet still counts
    notice.outputs |= outputs;
    notice.minutes = minutes;
}

/* Presence */

void agent_watch_called(void) {
    called = true;
    called_ms = core_now_ms();
}

void agent_watch_task(int auto_off_minutes, uint32_t reserved) {
    uint32_t now = core_now_ms(), outputs = owned;
    if (!outputs) return;
    // A supply that did not confirm a Stop is tried again even while agents call
    bool idle = auto_off_minutes > 0 && now - called_ms >= (uint32_t)auto_off_minutes * 60000u;
    if (!idle && !stopped) return;
    if (power_failed && now - power_failed_ms < RETRY_MS) outputs &= ~AGENT_POWER_BIT;
    if (!stopped && (reserved & PORT_GPIO)) outputs &= ~PIN_BITS;
    if (!stopped && (reserved & PORT_POWER)) outputs &= ~AGENT_POWER_BIT;
    if (!outputs) return;
    outputs = switch_off(outputs);
    if (!outputs) return;
    add_entry("board")->outputs = outputs;
    remember(outputs, stopped ? 0 : auto_off_minutes);
}

/* Stop */

bool agent_watch_stop(bool stop) {
    if (stop != stopped) add_entry("user")->tool = stop ? "stop" : "allow";
    stopped = stop;
    if (!stop) return true;
    uint32_t outputs = switch_off(owned);
    if (outputs) add_entry("board")->outputs = outputs;
    remember(outputs, 0);
    return !(owned & AGENT_POWER_BIT);
}

bool agent_watch_stopped(void) { return stopped; }

void agent_watch_add_notice(json_out_t *out) {
    char text[200], list[40] = "";
    size_t used = 0;
    if (!notice.outputs) return;
    for (int i = 0; i < PICOLAB_NUM_DIGITAL_PINS; i++) {
        if (notice.outputs & (1u << i)) used += (size_t)snprintf(list + used, sizeof(list) - used, "%sD%d", used ? ", " : "", i + 1);
    }
    if (notice.outputs & AGENT_POWER_BIT) snprintf(list + used, sizeof(list) - used, "%sADJ", used ? ", " : "");
    if (notice.minutes) {
        snprintf(text, sizeof(text), "These outputs were switched off because no tool was called for %d minute%s: %s. "
                                     "Set them again if they are still needed.", notice.minutes, notice.minutes == 1 ? "" : "s", list);
    } else {
        snprintf(text, sizeof(text), "The user pressed Stop, which switched these outputs off: %s.", list);
    }
    json_add_string(out, "notice", text);
    memset(&notice, 0, sizeof(notice));
}

/* Activity */

void agent_watch_log(bool mcp, const char *tool, const char *arguments, size_t length, const char *error) {
    const char *by = mcp ? "mcp" : "http";
    char text[LOG_ARGUMENTS];
    bool cut = length >= sizeof(text);
    if (cut) length = sizeof(text) - 1;
    // Not in the middle of a character
    while (cut && length && ((unsigned char)arguments[length] & 0xC0) == 0x80) length--;
    for (size_t i = 0; i < length; i++) text[i] = (unsigned char)arguments[i] < 0x20 ? ' ' : arguments[i];
    text[length] = '\0';

    if (entry_count) {
        log_entry_t *last = &entries[(entry_count - 1) % LOG_ENTRIES];
        if (last->tool == tool && last->by == by && last->error == error && last->cut == cut && !cut &&
            last->count < UINT16_MAX && strcmp(last->arguments, text) == 0) {
            last->count++;
            last->time_ms = core_now_ms();
            changes++;
            return;
        }
    }
    log_entry_t *entry = add_entry(by);
    entry->tool = tool;
    entry->error = error;
    entry->cut = cut;
    memcpy(entry->arguments, text, length + 1);
}

agent_summary_t agent_watch_summary(void) {
    return (agent_summary_t){ changes, owned, stopped, called ? (long)((core_now_ms() - called_ms) / 1000u) : -1 };
}

void agent_watch_describe(json_out_t *out) {
    uint32_t now = core_now_ms();
    json_add_bool(out, "stopped", stopped);
    agent_watch_add_outputs(out, "outputs_on", owned);
    json_open(out, "activity", '['); // Newest first
    for (uint32_t i = 0; i < LOG_ENTRIES && i < entry_count; i++) {
        const log_entry_t *entry = &entries[(entry_count - 1 - i) % LOG_ENTRIES];
        json_open(out, NULL, '{');
        json_add_int(out, "seconds_ago", (long)((now - entry->time_ms) / 1000u));
        json_add_string(out, "by", entry->by);
        if (entry->tool) json_add_string(out, "tool", entry->tool);
        if (entry->arguments[0]) json_add_string(out, "arguments", entry->arguments);
        if (entry->cut) json_add_bool(out, "cut", true);
        if (entry->count > 1) json_add_int(out, "count", entry->count);
        if (entry->outputs) agent_watch_add_outputs(out, "switched_off", entry->outputs);
        if (entry->error) json_add_string(out, "error", entry->error);
        json_close(out, '}');
    }
    json_close(out, ']');
}
