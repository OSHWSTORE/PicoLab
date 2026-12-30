const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const source = fs.readFileSync(path.join(__dirname, '../main.c'), 'utf8');
function section(start, end) {
    const from = source.indexOf(start);
    const to = source.indexOf(end, from);
    assert.ok(from >= 0 && to > from, `Missing firmware section: ${start}`);
    return source.slice(from, to);
}
function compileAndRun(program) {
    const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'picolab-test-'));
    const executable = path.join(directory, 'test');
    try {
        const build = spawnSync('cc', ['-std=c11', '-Wall', '-Wextra', '-x', 'c', '-o', executable, '-'], {
            input: program, encoding: 'utf8'
        });
        assert.equal(build.status, 0, build.stderr);
        const run = spawnSync(executable, [], { encoding: 'utf8' });
        assert.equal(run.status, 0, run.stderr);
    } finally {
        if (fs.existsSync(executable)) fs.unlinkSync(executable);
        fs.rmdirSync(directory);
    }
}

// The checks need no declarations other than the standard headers
function originCode() {
    return section('// HTTP request origin checks.', '// HTTP CGI routing map');
}

test('UART accepts chained buffers and rejects excess, occupied and concurrent requests', () => {
    const callbacks = originCode() + section('err_t httpd_post_begin(', '// Handles deferred bootloader');
    compileAndRun(`
        #include <assert.h>
        #include <stdbool.h>
        #include <stdint.h>
        #include <stdio.h>
        #include <string.h>
        #include <strings.h>
        typedef int err_t;
        typedef uint16_t u16_t;
        typedef uint8_t u8_t;
        enum { ERR_OK = 0, ERR_VAL = -1, UART_TX_BUF_SIZE = 2048 };
        struct pbuf { struct pbuf *next; void *payload; u16_t len, tot_len; };
        static int freed;
        static void pbuf_free(struct pbuf *p) { (void)p; freed++; }
        static uint8_t uart_tx_buffer[UART_TX_BUF_SIZE];
        static uint16_t uart_tx_head, uart_tx_tail;
        static void *current_post_connection;
        static int uart_post_remaining;
        static bool uart_post_failed;
        static bool agent_http_owns(const char *uri) { return strcmp(uri, "/mcp") == 0; }
        static bool agent_http_post_active(void *c) { (void)c; return false; }
        static err_t agent_http_post_receive(void *c, struct pbuf *p) { (void)c; (void)p; return ERR_VAL; }
        static void agent_http_post_finished(void *c, char *uri, u16_t length) { (void)c; (void)uri; (void)length; }
        static err_t agent_http_post_begin(void *c, const char *uri, const char *headers, u16_t length, int content,
                                           char *response, u16_t response_length, u8_t *window) {
            (void)c; (void)uri; (void)headers; (void)length; (void)content; (void)response; (void)response_length; (void)window;
            return ERR_OK;
        }
        ${callbacks}
        int main(void) {
            char response[80] = {0};
            int one, two;
            u8_t window = 1;
            const char *foreign = "HTTP/1.1\\r\\nHost: 192.168.7.1\\r\\nOrigin: http://example.com\\r\\n\\r\\n";
            assert(httpd_post_begin(&one, "/uart_tx", foreign, (u16_t)strlen(foreign), 4, response, sizeof(response), &window) == ERR_VAL);
            assert(strstr(response, "forbidden") && current_post_connection == NULL);
            assert(httpd_post_begin(&one, "/uart_tx", "", 0, 2048, response, sizeof(response), &window) == ERR_VAL);
            assert(strstr(response, "too-large"));
            assert(httpd_post_begin(&one, "/uart_tx", "", 0, 4, response, sizeof(response), &window) == ERR_OK);
            assert(httpd_post_begin(&two, "/uart_tx", "", 0, 1, response, sizeof(response), &window) == ERR_VAL);
            assert(strstr(response, "busy"));
            struct pbuf b = { NULL, "CD", 2, 2 };
            struct pbuf a = { &b, "AB", 2, 4 };
            assert(httpd_post_receive_data(&one, &a) == ERR_OK && freed == 1);
            assert(uart_tx_head == 4 && memcmp(uart_tx_buffer, "ABCD", 4) == 0);
            httpd_post_finished(&one, response, sizeof(response));
            assert(strcmp(response, "/ok.json") == 0 && current_post_connection == NULL);
            uart_tx_head = 2047; uart_tx_tail = 0;
            assert(httpd_post_begin(&one, "/uart_tx", "", 0, 1, response, sizeof(response), &window) == ERR_VAL);
            assert(strstr(response, "busy"));
            uart_tx_head = uart_tx_tail = 0;
            assert(httpd_post_begin(&one, "/uart_tx", "", 0, 4, response, sizeof(response), &window) == ERR_OK);
            httpd_post_finished(&one, response, sizeof(response));
            assert(strstr(response, "uart-error"));
            return 0;
        }
    `);
});

test('power failures keep actual telemetry visible and never confirm an uncertain state', () => {
    const enable = section('static bool rail_hw_enable(bool enabled) {', '#else\n// Stub functions');
    const control = section('static void psu_refresh_telemetry(void) {', '// Oscilloscope buffer definitions');
    compileAndRun(`
        #include <assert.h>
        #include <math.h>
        #include <stdbool.h>
        #include <stdint.h>
        #include <string.h>
        #define PICOLAB_HAS_ADJ_RAIL 1
        #define PICOLAB_RAIL_VOUT_MIN_MV 800
        #define PICOLAB_RAIL_VOUT_MAX_MV 5000
        #define MP28167_CTL1_EN_BIT 0x80u
        #define MP28167_REG_CTL1 4u
        static uint8_t rail_ctl1_shadow = 0x80;
        static volatile uint16_t shared_psu_real[4] = {1, 2, 3, 3300}, shared_psu_mock[4];
        static volatile bool psu_5v_enabled = true, psu_3v3_enabled = true, psu_adj_enabled = true;
        static volatile bool psu_adj_state_known = true;
        static volatile bool psu_adj_voltage_known = true, psu_adj_current_known = true;
        static volatile uint16_t psu_adj_voltage_mv = 1100, psu_adj_current_ma = 500;
        static volatile bool send_sysinfo_pending;
        static int calls, fail_call;
        static int ok(void) { return ++calls != fail_call; }
        static bool rail_hw_set_current_ma(uint16_t value) { (void)value; return ok(); }
        static bool rail_hw_set_voltage_mv(uint16_t value) { (void)value; return ok(); }
        static bool rail_write_u8(uint8_t reg, uint8_t value) { (void)reg; (void)value; return ok(); }
        static void busy_wait_us_32(uint32_t value) { (void)value; }
        static void agent_power_changed(void) {}
        ${enable}
        ${control}
        int main(void) {
            fail_call = 1; calls = 0;
            assert(!psu_set_rail_state("adj", false));
            assert(!psu_adj_state_known && psu_adj_enabled && send_sysinfo_pending);
            assert(shared_psu_mock[2] == 3 && shared_psu_mock[3] == 3300);
            fail_call = 0; calls = 0;
            assert(psu_set_rail_state("adj", false));
            assert(psu_adj_state_known && !psu_adj_enabled && shared_psu_mock[3] == 0);
            fail_call = 1; calls = 0;
            assert(!psu_set_adj_voltage(3.3f));
            assert(!psu_adj_state_known && !psu_adj_voltage_known && psu_adj_current_known);
            assert(psu_adj_voltage_mv == 1100 && shared_psu_mock[3] == 3300);
            fail_call = 0; calls = 0;
            assert(psu_set_rail_state("adj", false));
            assert(psu_adj_state_known && !psu_adj_voltage_known && psu_adj_current_known);
            fail_call = 4; calls = 0;
            assert(!psu_set_rail_state("adj", true));
            assert(!psu_adj_state_known && calls == 5 && !(rail_ctl1_shadow & MP28167_CTL1_EN_BIT));
            assert(!psu_adj_voltage_known && !psu_adj_current_known);
            fail_call = 0; calls = 0;
            assert(psu_set_rail_state("adj", true));
            assert(psu_adj_state_known && psu_adj_voltage_known && psu_adj_current_known);
            // Values the supply cannot reach are refused, never replaced by the nearest one
            calls = 0;
            assert(!psu_set_adj_voltage(99.0f) && !psu_set_adj_voltage(0.5f) && !psu_set_adj_voltage(NAN));
            assert(!psu_set_adj_current(0) && !psu_set_adj_current(75) && !psu_set_adj_current(5050));
            assert(calls == 0 && psu_adj_state_known && psu_adj_voltage_mv == 1100);
            return 0;
        }
    `);
});

test('SSE clients receive broadcasts independently and late logic clients never get partial captures', () => {
    const state = section('#define SSE_MAX_CLIENTS', 'static volatile bool browser_connection_active');
    const sse = originCode() + section('typedef enum { SSE_ALL', '// Starts the TCP listener');
    compileAndRun(`
        #include <assert.h>
        #include <stdbool.h>
        #include <stdint.h>
        #include <stdio.h>
        #include <string.h>
        #include <strings.h>
        typedef int err_t;
        typedef uint16_t u16_t;
        enum { ERR_OK = 0, ERR_ABRT = -1, ERR_MEM = -2, TCP_WRITE_FLAG_COPY = 1 };
        struct pbuf { uint16_t tot_len; const char *text; };
        struct tcp_pcb { void *arg; unsigned capacity, writes, queued; bool aborted, closed; char last[300]; };
        #define TCP_MSS 1460
        #define TCP_SND_QUEUELEN 32
        static unsigned now_ms = 10;
        static bool send_sysinfo_pending, browser_connection_active;
        ${state}
        static uint32_t get_absolute_time(void) { return now_ms; }
        static uint32_t to_ms_since_boot(uint32_t t) { return t; }
        static void tcp_arg(struct tcp_pcb *p, void *arg) { p->arg = arg; }
        static void tcp_err(struct tcp_pcb *p, void (*fn)(void *, err_t)) { (void)p; (void)fn; }
        static void tcp_recv(struct tcp_pcb *p, err_t (*fn)(void *, struct tcp_pcb *, struct pbuf *, err_t)) { (void)p; (void)fn; }
        static void tcp_abort(struct tcp_pcb *p) { p->aborted = true; }
        static err_t tcp_close(struct tcp_pcb *p) { p->closed = true; return ERR_OK; }
        static void tcp_recved(struct tcp_pcb *p, u16_t n) { (void)p; (void)n; }
        static uint16_t pbuf_copy_partial(const struct pbuf *p, void *to, uint16_t n, uint16_t from) {
            memcpy(to, p->text + from, n); return n;
        }
        static struct pbuf text_pbuf(const char *text) { return (struct pbuf){ (uint16_t)strlen(text), text }; }
        static void pbuf_free(struct pbuf *p) { (void)p; }
        static void tcp_nagle_disable(struct tcp_pcb *p) { (void)p; }
        static u16_t tcp_sndbuf(struct tcp_pcb *p) { return p->capacity; }
        static u16_t tcp_sndqueuelen(struct tcp_pcb *p) { return p->queued; }
        static err_t tcp_write(struct tcp_pcb *p, const void *data, u16_t len, int flags) {
            (void)flags; if (len < sizeof(p->last)) { memcpy(p->last, data, len); p->last[len] = 0; } p->writes++; return ERR_OK;
        }
        static void tcp_output(struct tcp_pcb *p) { (void)p; }
        ${sse}
        int main(void) {
            struct tcp_pcb a = { .capacity = 1000 }, b = { .capacity = 1000 }, c = { .capacity = 1000 };
            struct pbuf request = text_pbuf("GET / HTTP/1.1\\r\\nHost: 192.168.7.1:8080\\r\\n\\r\\n");
            assert(sse_accept_cb(NULL, &a, ERR_OK) == ERR_OK);
            assert(sse_accept_cb(NULL, &b, ERR_OK) == ERR_OK);
            sse_recv_cb(a.arg, &a, &request, ERR_OK);
            sse_recv_cb(b.arg, &b, &request, ERR_OK);
            sse_send_headers();
            assert(browser_connection_active && a.writes == 1 && b.writes == 1);
            assert(sse_broadcast("x", 1, SSE_ALL));
            assert(a.writes == 2 && b.writes == 2);
            assert(sse_broadcast("start", 5, SSE_LOGIC_START));
            assert(sse_accept_cb(NULL, &c, ERR_OK) == ERR_OK);
            sse_recv_cb(c.arg, &c, &request, ERR_OK);
            sse_send_headers();
            assert(sse_broadcast("part", 4, SSE_LOGIC_PART));
            assert(a.writes == 4 && b.writes == 4 && c.writes == 1);
            assert(sse_broadcast("end", 3, SSE_LOGIC_END));
            b.capacity = 10;
            assert(!sse_ready(100, SSE_ALL));
            assert(sse_broadcast("x", 1, SSE_ALL));
            now_ms += 2001;
            assert(sse_ready(100, SSE_ALL));
            assert(b.aborted && !a.aborted && !c.aborted);
            // Free buffer space alone is not enough when the segment queue is full
            c.queued = TCP_SND_QUEUELEN - 1;
            assert(!sse_ready(100, SSE_ALL));
            c.queued = 0;
            assert(sse_ready(100, SSE_ALL) && !c.aborted);
            // Connections without a request give their slot back
            struct tcp_pcb idle = { .capacity = 1000 };
            assert(sse_accept_cb(NULL, &idle, ERR_OK) == ERR_OK);
            now_ms += 4999;
            sse_send_headers();
            assert(!idle.aborted);
            now_ms += 1;
            sse_send_headers();
            assert(idle.aborted && !a.aborted && !c.aborted);

            // A request may arrive in pieces; the page's origin is named in the reply
            struct tcp_pcb page = { .capacity = 1000 };
            struct pbuf first = text_pbuf("GET / HTTP/1.1\\r\\nHost: pico.lab:8080\\r\\nUser-Agent: Mozilla/5.0\\r\\n");
            struct pbuf rest = text_pbuf("Origin: http://pico.lab\\r\\n\\r\\n");
            assert(sse_accept_cb(NULL, &page, ERR_OK) == ERR_OK);
            assert(sse_recv_cb(page.arg, &page, &first, ERR_OK) == ERR_OK);
            sse_send_headers();
            assert(page.writes == 0);
            assert(sse_recv_cb(page.arg, &page, &rest, ERR_OK) == ERR_OK);
            sse_send_headers();
            assert(strstr(page.last, "200 OK") && strstr(page.last, "Allow-Origin: http://pico.lab\\r\\n\\r\\n"));
            assert(sse_recv_cb(page.arg, &page, NULL, ERR_OK) == ERR_OK && page.closed);

            // Another website is refused and its slot becomes free again
            for (int i = 0; i < 6; i++) {
                struct tcp_pcb other = { .capacity = 1000 };
                struct pbuf foreign = text_pbuf("GET / HTTP/1.1\\r\\nHost: 192.168.7.1:8080\\r\\nOrigin: http://example.com\\r\\n\\r\\n");
                assert(sse_accept_cb(NULL, &other, ERR_OK) == ERR_OK);
                assert(sse_recv_cb(other.arg, &other, &foreign, ERR_OK) == ERR_OK);
                sse_send_headers();
                assert(strstr(other.last, "403") && other.closed && !other.arg);
            }

            // So is a request that never ends
            static char endless[1001]; memset(endless, 'x', 1000);
            struct tcp_pcb large = { .capacity = 1000 };
            struct pbuf part = text_pbuf(endless);
            assert(sse_accept_cb(NULL, &large, ERR_OK) == ERR_OK);
            assert(sse_recv_cb(large.arg, &large, &part, ERR_OK) == ERR_OK);
            assert(sse_recv_cb(large.arg, &large, &part, ERR_OK) == ERR_ABRT && large.aborted);
            return 0;
        }
    `);
});

test('base64, run-length chunks, number parsing and PWM settings are correct at their limits', () => {
    const base64 = section('static const char b64_table[]', 'static const char *query_value(');
    const rle = section('static size_t rle_encode_chunk(', '// Processes the large logic analyzer');
    const nibble = section('static int hex_nibble(char', '\n}\n') + '\n}\n';
    const number = section('static bool parse_uint_auto(const char *text, unsigned int *value) {', '\n}\n') + '\n}\n';
    const pwm = section('static void pwm_calculate(', 'static bool pwm_pin_active(');
    compileAndRun(`
        #include <assert.h>
        #include <ctype.h>
        #include <errno.h>
        #include <limits.h>
        #include <stdbool.h>
        #include <stdint.h>
        #include <stdlib.h>
        #include <string.h>
        #define PWM_MAX_PERIOD 65535u
        ${base64}
        ${rle}
        ${nibble}
        ${number}
        enum { clk_sys };
        static uint32_t clock_get_hz(int clock) { (void)clock; return 192000000u; }
        ${pwm}
        static uint8_t samples[80000], decoded[80000];
        static void check_rle(size_t count) {
            uint8_t chunk[384];
            size_t position = 0, total = 0;
            while (position < count) {
                size_t length = rle_encode_chunk(samples, count, &position, chunk, sizeof(chunk));
                assert(length > 0 && length % 2 == 0);
                assert(position == count || length == sizeof(chunk));
                for (size_t i = 0; i < length; i += 2) {
                    assert(chunk[i + 1] > 0 && total + chunk[i + 1] <= count);
                    memset(decoded + total, chunk[i], chunk[i + 1]);
                    total += chunk[i + 1];
                }
            }
            assert(total == count && memcmp(samples, decoded, count) == 0);
        }
        static double pwm_hz(uint32_t hz) {
            uint32_t div16, period;
            pwm_calculate(192000000u, hz, &div16, &period);
            assert(div16 >= 16 && div16 <= 4095 && period >= 2 && period <= PWM_MAX_PERIOD);
            return 192000000.0 * 16 / div16 / period;
        }
        int main(void) {
            char text[16];
            assert(base64_encode((const uint8_t *)"", 0, text) == 0 && !strcmp(text, ""));
            base64_encode((const uint8_t *)"f", 1, text); assert(!strcmp(text, "Zg=="));
            base64_encode((const uint8_t *)"fo", 2, text); assert(!strcmp(text, "Zm8="));
            base64_encode((const uint8_t *)"foo", 3, text); assert(!strcmp(text, "Zm9v"));

            check_rle(sizeof(samples));
            for (size_t i = 0; i < sizeof(samples); i++) samples[i] = i & 1; // Twice the input size
            check_rle(sizeof(samples));
            for (size_t i = 0; i < sizeof(samples); i++) samples[i] = (i / 255) * 7;
            check_rle(sizeof(samples));
            check_rle(1);

            unsigned value = 0;
            assert(parse_uint_auto("010", &value) && value == 10);
            assert(parse_uint_auto("0x1F", &value) && value == 31);
            assert(!parse_uint_auto("-1", &value) && !parse_uint_auto("", &value));
            assert(!parse_uint_auto("12x", &value) && !parse_uint_auto("99999999999", &value));

            // The lowest one must be reached, the next lower one must be out of reach
            assert(core_pwm_min_hz() == 12 && pwm_hz(11) > 11.1);
            const uint32_t rates[] = { core_pwm_min_hz(), 50, 1000, 20000, 1000000, 96000000 };
            for (unsigned i = 0; i < 6; i++) {
                double actual = pwm_hz(rates[i]);
                assert(actual > rates[i] * 0.99 && actual < rates[i] * 1.01);
            }
            pwm_hz(1);
            pwm_hz(4000000000u);
            return 0;
        }
    `);
});

// Builds a small lwIP server from its source file with a mocked UDP layer
const udpMock = `
    #include <arpa/inet.h>
    #include <assert.h>
    #include <stdbool.h>
    #include <stddef.h>
    #include <stdint.h>
    #include <stdio.h>
    #include <string.h>
    #undef BYTE_ORDER
    #undef LITTLE_ENDIAN
    #define LITTLE_ENDIAN 1234
    #define BYTE_ORDER LITTLE_ENDIAN
    typedef int err_t;
    typedef uint16_t u16_t;
    enum { ERR_OK = 0, ERR_MEM = -1, PBUF_TRANSPORT, PBUF_POOL };
    typedef struct { uint32_t addr; } ip4_addr_t;
    typedef ip4_addr_t ip_addr_t;
    #define IP_ADDR_ANY NULL
    struct pbuf { void *payload; u16_t len, tot_len; uint8_t if_idx; };
    struct netif { ip4_addr_t ip, mask; };
    struct udp_pcb { int unused; };
    typedef void (*udp_recv_fn)(void *, struct udp_pcb *, struct pbuf *, const ip_addr_t *, u16_t);
    static struct udp_pcb the_pcb;
    static udp_recv_fn receive;
    static uint8_t sent[1024], out_data[1024];
    static struct pbuf out_pbuf;
    static unsigned sent_length;
    static ip_addr_t sent_to;
    static void udp_init(void) {}
    static struct udp_pcb *udp_new(void) { return &the_pcb; }
    static err_t udp_bind(struct udp_pcb *p, const ip_addr_t *a, u16_t port) { (void)p; (void)a; (void)port; return ERR_OK; }
    static void udp_recv(struct udp_pcb *p, udp_recv_fn fn, void *arg) { (void)p; (void)arg; receive = fn; }
    static void udp_remove(struct udp_pcb *p) { (void)p; }
    static struct pbuf *pbuf_alloc(int layer, unsigned length, int type) {
        (void)layer; (void)type;
        assert(length <= sizeof(out_data));
        out_pbuf = (struct pbuf){ out_data, length, length, 0 };
        return &out_pbuf;
    }
    static void pbuf_free(struct pbuf *p) { (void)p; }
    static err_t udp_sendto(struct udp_pcb *p, struct pbuf *b, const ip_addr_t *to, u16_t port) {
        (void)p; (void)port;
        memcpy(sent, b->payload, b->len);
        sent_length = b->len;
        sent_to = *to;
        return ERR_OK;
    }
`;
function sourceWithoutIncludes(name) {
    return fs.readFileSync(path.join(__dirname, '..', name), 'utf8').replace(/^#include.*$/gm, '');
}
function declarations(name, start) {
    const text = fs.readFileSync(path.join(__dirname, '..', name), 'utf8');
    const from = text.indexOf(start);
    const to = text.indexOf('#ifdef __cplusplus', from);
    assert.ok(from >= 0 && to > from);
    return text.slice(from, to);
}

test('DHCP server handles renewals, conflicts, releases, short packets and an exhausted pool', () => {
    compileAndRun(`
        ${udpMock}
        static struct netif the_netif;
        static struct netif *netif_get_by_index(uint8_t i) { (void)i; return &the_netif; }
        #define netif_ip4_addr(n) (&(n)->ip)
        #define netif_ip4_netmask(n) (&(n)->mask)
        #define ip4_addr_isany_val(a) ((a).addr == 0)
        #define ip4_addr_isany(a) ((a)->addr == 0)
        #define ip4_addr_get_u32(a) ((a)->addr)
        #define ip_addr_set_ip4_u32(a, v) ((a)->addr = (v))
        #define ip4_addr_netcmp(a, b, m) (((a)->addr & (m)->addr) == ((b)->addr & (m)->addr))
        static u16_t pbuf_copy_partial(const struct pbuf *p, void *to, u16_t n, u16_t offset) {
            assert(offset == 0);
            if (n > p->len) n = p->len;
            memcpy(to, p->payload, n);
            return n;
        }
        static err_t pbuf_take(struct pbuf *p, const void *data, u16_t n) { memcpy(p->payload, data, n); return ERR_OK; }
        ${declarations('dhserver.h', 'typedef struct dhcp_entry')}
        void dhserv_free(void);
        ${sourceWithoutIncludes('dhserver.c')}
        #define IP(d) htonl(0xC0A80700u | (d))
        static dhcp_entry_t entries[] = { {{0}, {0}, 60}, {{0}, {0}, 60}, {{0}, {0}, 60} };
        // Returns the reply type, 0 for none. 'ip' goes to option 50, 'ciaddr' to the header.
        static int exchange(int type, uint8_t mac, uint32_t ip, uint32_t ciaddr, uint32_t server) {
            static DHCP_TYPE m;
            memset(&m, 0, sizeof(m));
            m.dp_op = 1;
            m.dp_chaddr[5] = mac;
            memcpy(m.dp_ciaddr, &ciaddr, 4);
            uint8_t *o = m.dp_options;
            *o++ = DHCP_PAD; // Must be skipped
            *o++ = DHCP_MESSAGETYPE; *o++ = 1; *o++ = type;
            if (ip) { *o++ = DHCP_IPADDRESS; *o++ = 4; memcpy(o, &ip, 4); o += 4; }
            if (server) { *o++ = DHCP_SERVERID; *o++ = 4; memcpy(o, &server, 4); o += 4; }
            *o++ = DHCP_END;
            struct pbuf p = { &m, o - (uint8_t *)&m, o - (uint8_t *)&m, 0 };
            sent_length = 0;
            receive(NULL, &the_pcb, &p, NULL, 68);
            if (!sent_length) return 0;
            DHCP_TYPE *reply = (DHCP_TYPE *)sent;
            assert(reply->dp_op == 2 && reply->dp_options[0] == DHCP_MESSAGETYPE);
            return reply->dp_options[2];
        }
        static uint32_t offered(void) { uint32_t ip; memcpy(&ip, ((DHCP_TYPE *)sent)->dp_yiaddr, 4); return ip; }
        int main(void) {
            the_netif.ip.addr = IP(1);
            the_netif.mask.addr = htonl(0xFFFFFF00u);
            for (int i = 0; i < 3; i++) entries[i].addr.addr = IP(2 + i);
            dhcp_config_t c = { {0}, 67, {0}, "usb", 3, entries };
            assert(dhserv_init(&c) == ERR_OK);

            assert(exchange(DHCP_DISCOVER, 1, 0, 0, 0) == DHCP_OFFER && offered() == IP(2));
            assert(exchange(DHCP_REQUEST, 1, IP(2), 0, IP(1)) == DHCP_ACK && offered() == IP(2));
            assert(sent_to.addr == IP(255));
            // Renewal
            assert(exchange(DHCP_REQUEST, 1, 0, IP(2), 0) == DHCP_ACK && offered() == IP(2));
            assert(sent_to.addr == IP(2));
            // Address of another host, and one outside the pool: rejected, own lease kept
            assert(exchange(DHCP_REQUEST, 2, IP(2), 0, 0) == DHCP_NAK && offered() == 0);
            assert(exchange(DHCP_REQUEST, 1, IP(99), 0, 0) == DHCP_NAK && entries[0].mac[5] == 1);
            // Other servers and networks are none of our business
            assert(exchange(DHCP_REQUEST, 1, IP(2), 0, IP(77)) == 0);
            assert(exchange(DHCP_REQUEST, 1, htonl(0x0A000005u), 0, 0) == 0);
            assert(exchange(DHCP_RELEASE, 1, 0, IP(2), 0) == 0 && entries[0].mac[5] == 0);
            // More hosts than addresses
            for (int mac = 10; mac < 20; mac++) {
                assert(exchange(DHCP_DISCOVER, mac, 0, 0, 0) == DHCP_OFFER);
                assert(exchange(DHCP_REQUEST, mac, offered(), 0, IP(1)) == DHCP_ACK);
            }
            // A truncated packet must not be completed with old data
            uint8_t request[100] = { 1 };
            request[33] = 5;
            struct pbuf p = { request, sizeof(request), sizeof(request), 0 };
            sent_length = 0;
            receive(NULL, &the_pcb, &p, NULL, 68);
            assert(sent_length == 0);
            return 0;
        }
    `);
});

test('DNS server answers A queries and returns an empty answer for other types', () => {
    compileAndRun(`
        ${udpMock}
        typedef bool (*dns_query_proc_t)(const char *name, ip4_addr_t *addr);
        void dnserv_free(void);
        ${sourceWithoutIncludes('dnserver.c')}
        static bool lookup(const char *name, ip4_addr_t *addr) {
            addr->addr = htonl(0xC0A80701u);
            return strcmp(name, "pico.lab") == 0;
        }
        static void ask(uint8_t first, uint8_t type) {
            uint8_t q[] = { 0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1,
                4, first, 'i', 'c', 'o', 3, 'l', 'a', 'b', 0, 0, type, 0, 1,
                0, 0, 41, 4, 208, 0, 0, 0, 0, 0, 0 }; // EDNS record
            struct pbuf p = { q, sizeof(q), sizeof(q), 0 };
            ip_addr_t from = { 1 };
            sent_length = 0;
            receive(NULL, &the_pcb, &p, &from, 5000);
        }
        int main(void) {
            assert(dnserv_init(NULL, 53, lookup) == ERR_OK);
            ask('p', 1);
            assert(sent_length == 26 + 16 && (sent[2] & 0x80) && sent[7] == 1 && sent[11] == 0);
            assert(sent[sent_length - 1] == 1 && sent[sent_length - 4] == 192);
            ask('p', 28);
            assert(sent_length == 26 && (sent[2] & 0x80) && (sent[3] & 15) == 0 && sent[7] == 0 && sent[11] == 0);
            ask('x', 1);
            assert(sent_length == 0);
            return 0;
        }
    `);
});

test('UART events never split a UTF-8 character but still deliver binary bytes', () => {
    const code = section('// Returns how many bytes at the end', '// Sends complete system health');
    compileAndRun(`
        #include <assert.h>
        #include <stdbool.h>
        #include <stdint.h>
        #include <stdio.h>
        #include <string.h>
        enum { SSE_ALL = 0 };
        static char uart_rx_buffer[256];
        static int uart_rx_len;
        static bool has_new_uart_data;
        static uint32_t uart_rx_last_us, now;
        static uint32_t time_us_32(void) { return now; }
        static char sent[4096];
        static bool sse_broadcast(const char *data, size_t len, int kind) {
            (void)kind;
            const char *text = strstr(data, "text\\": \\"") + 8;
            strncat(sent, text, len - (size_t)(text - data) - 4);
            strcat(sent, "|");
            return true;
        }
        ${code}
        static void put(const char *text) {
            size_t len = strlen(text);
            memcpy(uart_rx_buffer + uart_rx_len, text, len);
            uart_rx_len += (int)len;
            has_new_uart_data = true;
            uart_rx_last_us = now;
        }
        int main(void) {
            put("a\\xE4\\xB8"); assert(handle_sse_uart()); assert(!handle_sse_uart());
            put("\\xAD\\xF0\\x9F\\x98"); assert(handle_sse_uart()); assert(!handle_sse_uart());
            put("\\x80\\n"); assert(handle_sse_uart()); assert(!has_new_uart_data);
            assert(strcmp(sent, "a|\\xE4\\xB8\\xAD|\\xF0\\x9F\\x98\\x80\\\\n|") == 0);

            // A full 128-byte event stops before a character on its boundary
            sent[0] = 0;
            char text[160]; memset(text, 'x', 127); strcpy(text + 127, "\\xC3\\xA9z");
            put(text); assert(handle_sse_uart()); assert(handle_sse_uart()); assert(!has_new_uart_data);
            assert(strcmp(sent + 127, "|\\xC3\\xA9z|") == 0);

            // Stray bytes are sent at once if invalid, or after the wait if possibly unfinished
            sent[0] = 0;
            put("\\xFF"); assert(handle_sse_uart());
            put("\\x80\\x80\\x80"); assert(handle_sse_uart());
            put("\\xE4"); assert(!handle_sse_uart()); now += 100000; assert(handle_sse_uart());
            assert(!has_new_uart_data && strcmp(sent, "\\xFF|\\x80\\x80\\x80|\\xE4|") == 0);
            return 0;
        }
    `);
});

test('commands are accepted from the page and tools but not from other websites', () => {
    compileAndRun(`
        #include <assert.h>
        #include <stdbool.h>
        #include <stdint.h>
        #include <string.h>
        #include <strings.h>
        ${originCode()}
        #define PAGE "User-Agent: Mozilla/5.0\\r\\n"
        #define MARK "X-PicoLab: 1\\r\\n"
        static bool command(const char *headers) { return http_origin_allowed(headers, strlen(headers), false); }
        static bool stream(const char *headers) { return http_origin_allowed(headers, strlen(headers), true); }
        int main(void) {
            // The page under each of its addresses
            assert(command("HTTP/1.1\\r\\nHost: 192.168.7.1\\r\\n" PAGE MARK "\\r\\n"));
            assert(command("HTTP/1.1\\r\\nhost: PICO.lab:80\\r\\nx-picolab:1\\r\\norigin:http://pico.lab\\r\\n" PAGE "\\r\\n"));
            assert(command("HTTP/1.1\\r\\nHost: [fe80::1]\\r\\nOrigin: http://[fe80::1]\\r\\n" PAGE MARK "\\r\\n"));
            // Tools
            assert(command("HTTP/1.1\\r\\nHost: 192.168.7.1\\r\\nUser-Agent: curl/8\\r\\n\\r\\n"));
            assert(command("HTTP/1.0\\r\\n\\r\\n"));
            // Links and images on other sites have no Origin and cannot add the header
            assert(!command("HTTP/1.1\\r\\nHost: 192.168.7.1\\r\\n" PAGE "\\r\\n"));
            assert(!command("HTTP/1.1\\r\\nHost: 192.168.7.1\\r\\n" MARK "Origin: http://example.com\\r\\n\\r\\n"));
            assert(!command("HTTP/1.1\\r\\nHost: 192.168.7.1\\r\\n" MARK "Origin: http://192.168.7.10\\r\\n\\r\\n"));
            assert(!command("HTTP/1.1\\r\\nHost: 192.168.7.1\\r\\n" MARK "Origin: null\\r\\n\\r\\n"));
            // DNS rebinding: a website whose name points at this device
            assert(!command("HTTP/1.1\\r\\nHost: example.com\\r\\nOrigin: http://example.com\\r\\n" MARK "\\r\\n"));
            assert(!command("HTTP/1.1\\r\\nHost: 1.2.3.evil\\r\\n" MARK "\\r\\n"));
            assert(!command("HTTP/1.1\\r\\nHost: pico.lab.evil.com\\r\\n" MARK "\\r\\n"));
            assert(!command("HTTP/1.1\\r\\nHost:\\r\\n" MARK "\\r\\n"));
            // Event streams come from port 80 to port 8080 and cannot carry the header
            assert(stream("HTTP/1.1\\r\\nHost: 192.168.7.1:8080\\r\\nOrigin: http://192.168.7.1\\r\\n" PAGE "\\r\\n"));
            assert(!stream("HTTP/1.1\\r\\nHost: 192.168.7.1:8080\\r\\nOrigin: http://example.com\\r\\n" PAGE "\\r\\n"));
            assert(!stream("HTTP/1.1\\r\\nHost: 192.168.7.1:8080\\r\\n" PAGE "\\r\\n"));
            return 0;
        }
    `);
});

test('automation leases block a second page and reset outputs when the page disappears', () => {
    const code = section('#define AUTOMATION_LEASES', '// HTTP request origin checks.');
    compileAndRun(`
        #include <assert.h>
        #include <stdbool.h>
        #include <stdint.h>
        #include <stdio.h>
        #include <stdlib.h>
        #include <string.h>
        #define NUM_MANAGED_PINS 8
        #define PICOLAB_HAS_ADJ_RAIL 1
        static const uint8_t MANAGED_PINS[8];
        static uint32_t now = 0xFFFFF000u; // Close to the wrap of the millisecond counter
        static uint32_t inputs; static int adj_off; static bool adj_fails;
        static uint32_t get_absolute_time(void) { return now; }
        static uint32_t to_ms_since_boot(uint32_t t) { return t; }
        static bool debug_probe_pin_owned(int pin) { return pin == 6; }
        static bool config_pin_mode(int pin, uint8_t phys, const char *mode) {
            (void)phys; assert(strcmp(mode, "in") == 0); inputs |= 1u << pin; return true;
        }
        static bool psu_set_rail_state(const char *rail, bool on) {
            assert(strcmp(rail, "adj") == 0 && !on); adj_off++; return !adj_fails;
        }
        static const char *query_value(int n, char *names[], char *values[], const char *key) {
            for (int i = 0; i < n; i++) if (strcmp(names[i], key) == 0) return values[i];
            return NULL;
        }
        static int query_value_int(int n, char *names[], char *values[], const char *key, int fallback) {
            const char *value = query_value(n, names, values, key);
            return value ? atoi(value) : fallback;
        }
        ${code}
        static bool ask(const char *reply, char *action, char *id, char *ports, char *pins, char *adj) {
            char *names[] = { "action", "id", "ttl", "ports", "pins", "adj" };
            char *values[] = { action, id, "6000", ports, pins, adj };
            return strstr(cgi_lease_handler(0, 6, names, values), reply) != NULL;
        }
        int main(void) {
            assert(ask("invalid", "start", "0", "1", "0", "0"));
            assert(ask("ok", "start", "4294967295", "9", "0", "0"));
            assert(ask("busy", "start", "7", "8", "0", "0"));
            assert(ask("ok", "start", "7", "2", "0", "0"));
            assert(ask("lost", "renew", "8", "4", "1", "1"));
            assert(ask("ok", "renew", "4294967295", "9", "65", "0"));
            assert(ask("ok", "renew", "4294967295", "9", "2", "1")); // Adds to the earlier pins
            now += 5000; automation_lease_task();
            assert(ask("ok", "renew", "7", "2", "0", "0"));
            assert(!inputs && !adj_off);
            now += 1000; automation_lease_task();
            assert(inputs == 3 && adj_off == 1); // D7 belongs to the debug probe
            assert(ask("lost", "renew", "4294967295", "9", "0", "0"));
            assert(ask("ok", "start", "9", "9", "4", "0"));
            assert(ask("ok", "end", "9", "9", "4", "0"));
            assert(inputs == 3);
            assert(ask("ok", "start", "9", "9", "4", "1"));
            adj_fails = true;
            assert(ask("power-error", "safe", "9", "9", "0", "0"));
            assert(inputs == 7 && adj_off == 2);
            assert(ask("ok", "safe", "9", "9", "0", "0") && adj_off == 2);
            assert(ask("ok", "end", "7", "2", "0", "0"));
            for (int i = 0; i < 4; i++) { char id[2] = { (char)('1' + i), 0 }; assert(ask("ok", "start", id, "0", "0", "0")); }
            assert(ask("busy", "start", "9", "0", "0", "0"));
            return 0;
        }
    `);
});
