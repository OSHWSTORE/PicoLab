#ifndef PICOLAB_AGENT_HTTP_H
#define PICOLAB_AGENT_HTTP_H

// Connects the agent API to lwIP's web server: /mcp, /api/v1 and /api/v1/<command>

#include <stdbool.h>
#include <stdint.h>

#include "lwip/err.h"
#include "lwip/pbuf.h"

void agent_http_init(void);
void agent_http_task(void);

bool agent_http_owns(const char *uri);
void agent_http_check_get(const char *headers, uint16_t length);

// Called from the httpd_post_ functions in main.c
err_t agent_http_post_begin(void *connection, const char *uri, const char *headers, uint16_t headers_length,
                            int content_length, char *response_uri, uint16_t response_uri_length, uint8_t *auto_window);
bool agent_http_post_active(void *connection);
err_t agent_http_post_receive(void *connection, struct pbuf *p);
void agent_http_post_finished(void *connection, char *response_uri, uint16_t response_uri_length);

#endif
