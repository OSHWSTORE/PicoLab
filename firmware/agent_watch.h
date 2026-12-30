#ifndef PICOLAB_AGENT_WATCH_H
#define PICOLAB_AGENT_WATCH_H

// Watches over what AI agents do: which outputs they switched on, whether they are still there,
// what they did lately, and whether the user stopped them.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "json.h"

#define AGENT_POWER_BIT (1u << 8) // In a set of outputs, bits 0 to 7 are D1 to D8

// Every change of an output calls these, whoever makes it. The output then belongs to the user.
void agent_pin_changed(int pin);
void agent_power_changed(void);
// The agent API calls this afterwards for the outputs that it drives itself
void agent_watch_own(uint32_t outputs);
uint32_t agent_watch_outputs(void);
void agent_watch_add_outputs(json_out_t *out, const char *key, uint32_t outputs);

// Switches the outputs of agents off when none of them has called for some time.
// Those in reserved (PORT_ bits) wait until the browser script has finished.
void agent_watch_task(int auto_off_minutes, uint32_t reserved);
void agent_watch_called(void);

// Stopped agents can only read. Returns false if the supply could not be switched off.
bool agent_watch_stop(bool stop);
bool agent_watch_stopped(void);

// Tells the next caller once that its outputs were switched off
void agent_watch_add_notice(json_out_t *out);

// arguments may be cut short. error is a constant text, NULL after a success.
void agent_watch_log(bool mcp, const char *tool, const char *arguments, size_t length, const char *error);
void agent_watch_describe(json_out_t *out);

// For the page's status line. changes is different each time there is something new.
typedef struct {
    uint32_t changes, outputs;
    bool stopped;
    long idle_s; // -1 if no agent has called yet
} agent_summary_t;
agent_summary_t agent_watch_summary(void);

#endif
