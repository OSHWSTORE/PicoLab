#include "agent_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent_api.h"
#include "lwip/apps/fs.h"
#include "lwip/apps/httpd.h"

#if PICO_RP2040
#define MAX_BODY 2048
#define MAX_REQUESTS 2
#define MAX_REPLY (10u * 1024u)
#else
#define MAX_BODY 4096
#define MAX_REQUESTS 4
#define MAX_REPLY (32u * 1024u)
#endif
#define HEADER_SPACE 176u // Kept free before each reply for its HTTP headers
#define REPLY_URI "/api/reply"

typedef struct {
    void *connection;
    int expected, received;
    bool done;
    char header_text[AGENT_HEADERS][72];
    agent_request_t request;
    char body[];
} http_request_t;

static http_request_t *requests[MAX_REQUESTS];

// The web server asks for a file right after a request ends, so one finished reply waits here
static struct {
    char *memory; // NULL if the text is constant
    const char *data;
    size_t length;
} next_reply;

static bool get_refused; // The file that is opened next belongs to a refused GET request

static const char out_of_memory[] =
    "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\nCache-Control: no-store\r\n"
    "Connection: close\r\nContent-Length: 129\r\n\r\n"
    "{\"ok\":false,\"error\":{\"code\":\"out_of_memory\",\"message\":\"Not enough free memory for this request\",\"hint\":\"Try again in a second.\"}}";

static const char *status_text(int status) {
    switch (status) {
        case 200: return "OK";
        case 202: return "Accepted";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Content Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        default: return "Service Unavailable";
    }
}

static void reply_begin(json_out_t *out) {
    memset(out, 0, sizeof(*out));
    out->limit = MAX_REPLY;
    if (!json_out_reserve(out, 1024)) return;
    out->length = HEADER_SPACE;
    out->data[HEADER_SPACE - 1] = ':'; // The writer adds a comma after most other characters
}

// Puts the headers directly before the text and hands the memory over to next_reply
static void reply_finish(json_out_t *out, int status) {
    char headers[HEADER_SPACE + 1];
    if (next_reply.memory) free(next_reply.memory);
    if (out->failed || !out->data) {
        json_out_free(out);
        next_reply.memory = NULL;
        next_reply.data = out_of_memory;
        next_reply.length = sizeof(out_of_memory) - 1;
        return;
    }
    size_t length = out->length - HEADER_SPACE;
    size_t used = (size_t)snprintf(headers, sizeof(headers),
        "HTTP/1.1 %d %s\r\n%s%sCache-Control: no-store\r\nConnection: close\r\nContent-Length: %u\r\n\r\n",
        status, status_text(status), length ? "Content-Type: application/json\r\n" : "",
        status == 405 ? "Allow: POST\r\n" : "", (unsigned)length);
    next_reply.memory = out->data;
    next_reply.data = memcpy(out->data + HEADER_SPACE - used, headers, used);
    next_reply.length = used + length;
}

static void reply_error(int status, const char *code, const char *message, const char *hint) {
    json_out_t out;
    reply_begin(&out);
    json_raw(&out, "{\"ok\":false", 11);
    json_open(&out, "error", '{');
    json_add_string(&out, "code", code);
    json_add_string(&out, "message", message);
    json_add_string(&out, "hint", hint);
    json_close(&out, '}');
    json_close(&out, '}');
    reply_finish(&out, status);
}

const char *agent_tools_json(size_t *length) {
    static const char separator[] = "\r\n\r\n";
    struct fs_file file;
    memset(&file, 0, sizeof(file));
    if (fs_open(&file, "/agent-tools.json") != ERR_OK) return NULL;
    // The stored file begins with its HTTP headers. It is constant, so it stays valid after closing.
    const char *data = file.data;
    int size = file.len;
    fs_close(&file);
    for (int i = 0; i + 4 <= size; i++) {
        if (memcmp(data + i, separator, 4) == 0) {
            *length = (size_t)(size - i - 4);
            return data + i + 4;
        }
    }
    return NULL;
}

static bool is_path(const char *uri, const char *path) {
    size_t length = strlen(path);
    return strncmp(uri, path, length) == 0 && (uri[length] == '\0' || uri[length] == '?');
}

static const char *command_name(const char *uri) {
    return strncmp(uri, "/api/v1/", 8) == 0 ? uri + 8 : NULL;
}

bool agent_http_owns(const char *uri) {
    return is_path(uri, "/mcp") || is_path(uri, "/api/v1") || command_name(uri);
}

// Refused requests also continue to fs_open_custom(), which answers them with an error.
// Reading needs no X-PicoLab header: these commands change nothing, and other websites cannot
// see the reply. Requests for another host name are still refused.
void agent_http_check_get(const char *headers, uint16_t length) {
    get_refused = !http_same_origin(headers, length);
}

void agent_http_init(void) { agent_limits_load(); }

static http_request_t **find_request(void *connection) {
    for (int i = 0; i < MAX_REQUESTS; i++) {
        if (requests[i] && requests[i]->connection == connection) return &requests[i];
    }
    return NULL;
}

static err_t refuse(char *response_uri, uint16_t length) {
    snprintf(response_uri, length, REPLY_URI);
    return ERR_VAL;
}

err_t agent_http_post_begin(void *connection, const char *uri, const char *headers, uint16_t headers_length,
                            int content_length, char *response_uri, uint16_t response_uri_length, uint8_t *auto_window) {
    static const char *const names[AGENT_HEADERS] = { "MCP-Protocol-Version", "Mcp-Method", "Mcp-Name" };
    http_request_t **slot = NULL;
    size_t length;

    if (!http_origin_allowed(headers, headers_length, false)) {
        reply_error(403, "forbidden", "Requests from other websites are not accepted", "Call this address from a program, not from a web page.");
        return refuse(response_uri, response_uri_length);
    }
    if (is_path(uri, "/api/v1")) {
        reply_error(404, "unknown_command", "The command name is missing", "POST to /api/v1/<command>. GET /api/v1 describes all commands.");
        return refuse(response_uri, response_uri_length);
    }
    if (content_length <= 0) {
        reply_error(400, "invalid_json", "The request has no body", "Send a JSON object, {} if there is nothing to set.");
        return refuse(response_uri, response_uri_length);
    }
    if (content_length > MAX_BODY) {
        reply_error(413, "too_large", "The request body is too long", MAX_BODY == 4096 ? "Send at most 4096 bytes." : "Send at most 2048 bytes.");
        return refuse(response_uri, response_uri_length);
    }
    for (int i = 0; i < MAX_REQUESTS && !slot; i++) {
        if (!requests[i]) slot = &requests[i];
    }
    if (!slot) {
        reply_error(503, "busy", "Too many requests at the same time", "Wait for the other requests to finish.");
        return refuse(response_uri, response_uri_length);
    }
    http_request_t *request = calloc(1, sizeof(*request) + (size_t)content_length);
    if (!request) {
        json_out_t failed = { 0 };
        failed.failed = true;
        reply_finish(&failed, 503);
        return refuse(response_uri, response_uri_length);
    }
    request->connection = connection;
    request->expected = content_length;
    request->request.mcp = is_path(uri, "/mcp");
    request->request.from_page = http_header(headers, headers_length, "X-PicoLab", &length) != NULL;
    if (!request->request.mcp) {
        const char *name = command_name(uri);
        snprintf(request->request.tool, sizeof(request->request.tool), "%.*s", (int)strcspn(name, "?"), name);
    }
    for (int i = 0; i < AGENT_HEADERS; i++) {
        const char *value = http_header(headers, headers_length, names[i], &length);
        if (!value) continue;
        // One that is cut short does not match anything, as it should be
        snprintf(request->header_text[i], sizeof(request->header_text[i]), "%.*s", (int)length, value);
        request->request.headers[i] = request->header_text[i];
    }
    request->request.body = request->body;
    request->request.body_length = (size_t)content_length;
    *slot = request;
    *auto_window = 0; // The web server waits for httpd_post_data_recved() before it replies
    return ERR_OK;
}

bool agent_http_post_active(void *connection) { return find_request(connection) != NULL; }

err_t agent_http_post_receive(void *connection, struct pbuf *p) {
    http_request_t *request = *find_request(connection);
    if (!p) return ERR_OK;
    int length = p->tot_len;
    if (length > request->expected - request->received) length = request->expected - request->received;
    pbuf_copy_partial(p, request->body + request->received, (u16_t)length, 0);
    request->received += length;
    pbuf_free(p);
    return ERR_OK;
}

// Also called when the connection is lost before the reply is complete
void agent_http_post_finished(void *connection, char *response_uri, uint16_t response_uri_length) {
    http_request_t **slot = find_request(connection);
    http_request_t *request = *slot;
    if (request->done) {
        reply_finish(&request->request.reply, request->request.status);
        memset(&request->request.reply, 0, sizeof(request->request.reply)); // Belongs to next_reply now
        snprintf(response_uri, response_uri_length, REPLY_URI);
    }
    agent_release(&request->request);
    free(request);
    *slot = NULL;
}

void agent_http_task(void) {
    for (int i = 0; i < MAX_REQUESTS; i++) {
        http_request_t *request = requests[i];
        if (!request || request->done || request->received < request->expected) continue;
        if (!request->request.reply.data && !request->request.reply.failed) reply_begin(&request->request.reply);
        if (!agent_poll(&request->request)) continue;
        request->done = true;
        httpd_post_data_recved(request->connection, 0xFFFF); // Sends the reply and frees the request
    }
    agent_task();
}

// Runs a command that finishes at once
static void reply_get(const char *command) {
    agent_request_t *request = calloc(1, sizeof(*request));
    json_out_t none = { 0 };
    if (!request) {
        none.failed = true;
        reply_finish(&none, 503);
        return;
    }
    snprintf(request->tool, sizeof(request->tool), "%s", command);
    reply_begin(&request->reply);
    agent_poll(request);
    reply_finish(&request->reply, request->status);
    memset(&request->reply, 0, sizeof(request->reply));
    agent_release(request);
    free(request);
}

// The web server calls this for every file before it looks at the stored ones
int fs_open_custom(struct fs_file *file, const char *name) {
    const char *command = command_name(name);
    bool refused = get_refused;
    get_refused = false;
    if (refused) {
        reply_error(403, "forbidden", "Requests from other websites are not accepted", "Use the board's own address, for example http://192.168.7.1.");
    } else if (strcmp(name, REPLY_URI) == 0) {
        if (!next_reply.data) return 0;
    } else if (strcmp(name, "/mcp") == 0) {
        reply_error(405, "method_not_allowed", "This is the address of an MCP server (Streamable HTTP)", "Add it to an MCP client, for example: claude mcp add --transport http picolab http://192.168.7.1/mcp");
    } else if (strcmp(name, "/api/v1") == 0 || strcmp(name, "/api/v1/") == 0) {
        json_out_t out;
        reply_begin(&out);
        agent_describe(&out);
        reply_finish(&out, 200);
    } else if (command && strcmp(command, "get_state") == 0) {
        reply_get(command);
    } else if (command) {
        reply_error(405, "method_not_allowed", "This command needs a POST request", "POST a JSON object, {} if there is nothing to set. GET /api/v1 describes all commands.");
    } else if (strcmp(name, "/404.html") == 0) {
        reply_error(404, "not_found", "There is nothing at this address", "GET /api/v1 describes the commands for programs. The web page is at /.");
    } else if (strcmp(name, "/400.html") == 0) {
        reply_error(400, "bad_request", "The web server does not understand this request", "POST requests need a Content-Length header, and all headers together must stay short.");
    } else if (strcmp(name, "/501.html") == 0) {
        reply_error(501, "not_implemented", "The web server only knows GET and POST", "GET /api/v1 describes the commands for programs.");
    } else {
        return 0;
    }
    file->data = next_reply.data;
    file->len = (int)next_reply.length;
    file->index = file->len;
    file->flags = FS_FILE_FLAGS_HEADER_INCLUDED;
    file->pextension = next_reply.memory;
    memset(&next_reply, 0, sizeof(next_reply));
    return 1;
}

void fs_close_custom(struct fs_file *file) {
    free(file->pextension);
    file->pextension = NULL;
}
