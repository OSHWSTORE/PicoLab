#ifndef PICOLAB_AGENT_API_H
#define PICOLAB_AGENT_API_H

// Commands for AI agents and scripts. The same tools are offered as plain JSON over HTTP
// (/api/v1/...) and as an MCP server (/mcp). This part knows nothing about the web server.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board_core.h"
#include "json.h"

// The web server drops connections that stay silent for 8 s
#define AGENT_MAX_WAIT_MS 5000
#define AGENT_UART_MAX_SEND 1024u
#define AGENT_UART_MAX_REPLY 2048u
#define AGENT_CHANNELS (PICOLAB_NUM_DIGITAL_PINS + PICOLAB_NUM_ANALOG_CHANNELS + 4)

// What agents may do. Set by the user on the web page only and kept in flash.
typedef struct {
    int max_millivolts;
    int max_current_ma;
    uint8_t allowed_pins; // Bit 0 = D1
    int auto_off_minutes; // Without a call for this long, outputs of agents go off. 0 = never
} agent_limits_t;

typedef struct {
    float min, max, last;
    double sum;
    bool first;
    uint32_t changes;
} agent_channel_t;

typedef struct {
    const char *name;
    const char *value;
    size_t length;
} agent_header_t;

typedef enum { AGENT_HEADER_VERSION, AGENT_HEADER_METHOD, AGENT_HEADER_NAME, AGENT_HEADERS } agent_header_id_t;

typedef struct {
    // Set by the caller. The texts must stay valid until the request is released.
    bool mcp;
    bool from_page;       // Sent by the device's own web page
    char tool[24];        // Tool name for plain requests
    const char *headers[AGENT_HEADERS]; // MCP request headers, NULL if missing
    const char *body;
    size_t body_length;

    // The reply, complete once agent_poll() returned true
    int status;
    json_out_t reply;     // Begins with reserved bytes for the HTTP headers if the caller put some there

    // Internal
    const struct agent_tool *active;
    json_t arguments;
    json_t id;
    bool modern;
    bool allowed;
    size_t reply_start;
    size_t reply_tool_start;
    int stage;
    uint32_t started_ms;
    struct {
        const char *code;
        const char *hint;
        char field[40];
        char message[240];
        char allowed[160];
        int status;
    } error;
    union {
        struct { uint8_t pins; } configure;
        struct { double volts, milliamps; uint32_t samples, last_count; bool warn; } power;
        struct {
            uint32_t selected, samples, last_count;
            uint32_t duration_ms;
            agent_channel_t channel[AGENT_CHANNELS];
        } measure;
        struct {
            uint32_t start;    // First unread byte when the request began
            uint32_t scanned;
            uint32_t last_seen, last_seen_ms;
            uint32_t transmit_ms, timeout_ms, max_bytes, discarded;
            char wait_for[129];
            size_t wait_length;
            bool sent;
        } uart;
    } work;
} agent_request_t;

void agent_limits_load(void);
// Call this regularly. It switches outputs off that an agent left on.
void agent_task(void);
const agent_limits_t *agent_limits(void);

// Runs a request as far as possible. Call it again until it returns true.
bool agent_poll(agent_request_t *request);
// Frees the reply and gives up unfinished work
void agent_release(agent_request_t *request);
// Description of the plain JSON API, for GET /api/v1
void agent_describe(json_out_t *out);

// The tool list from html/agent-tools.json, supplied by the web server part
const char *agent_tools_json(size_t *length);

#endif
