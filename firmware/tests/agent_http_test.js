// Tests the agent API on a real board: PICOLAB_TEST_URL=http://192.168.7.1 node --test tests/agent_http_test.js
// Disconnect everything from the board first. Pins D1 and D4 and ADJ (up to 3.3 V) are switched on.
// It takes about 90 seconds and agents must not be stopped on the web page.
// PICOLAB_TEST_UART_LOOP=1 also tests the UART, if TX is wired to RX.
const { test, after } = require('node:test');
const assert = require('node:assert/strict');
const http = require('node:http');
const net = require('node:net');

const base = process.env.PICOLAB_TEST_URL;
const options = { skip: !base && 'PICOLAB_TEST_URL is not set' };
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

function send(method, path, body, headers = {}) {
    return new Promise((resolve, reject) => {
        const started = Date.now();
        const request = http.request(base + path, { method, agent: false, headers: {
            ...(body === undefined ? {} : { 'Content-Length': Buffer.byteLength(body) }), ...headers } }, response => {
            let text = '';
            response.setEncoding('utf8');
            response.on('data', chunk => { text += chunk; });
            response.on('end', () => {
                try {
                    resolve({ status: response.statusCode, headers: response.headers, body: text ? JSON.parse(text) : null, ms: Date.now() - started });
                } catch (error) { reject(new Error(`${error.message}: ${text.slice(0, 200)}`)); }
            });
        });
        request.setTimeout(9000, () => request.destroy(new Error('No reply')));
        request.on('error', reject);
        request.end(body);
    });
}
const call = (tool, args = {}, headers) => send('POST', `/api/v1/${tool}`, JSON.stringify(args), headers);
const page = { 'X-PicoLab': '1' };
let original;

test('describes itself and answers errors with JSON', options, async () => {
    const description = await send('GET', '/api/v1');
    assert.equal(description.body.tools.length, 8);
    const state = await send('GET', '/api/v1/get_state');
    original = state.body;
    assert.equal(state.body.ok, true);
    for (const [method, path, body, status] of [['GET', '/mcp', undefined, 405], ['GET', '/api/v1/set_power?voltage=1', undefined, 405], ['GET', '/nothing', undefined, 404],
        ['POST', '/api/v1', '{}', 404], ['POST', '/api/v1/nothing', '{}', 404], ['POST', '/api/v1/get_state', '', 400],
        ['POST', '/api/v1/get_state', '{', 400], ['POST', '/api/v1/uart', JSON.stringify({ send: 'x'.repeat(5000) }), 413],
        ['GET', '/api/reply', undefined, 404], ['PUT', '/mcp', '{}', 501]]) {
        const reply = await send(method, path, body);
        assert.equal(reply.status, status, `${method} ${path}`);
        assert.equal(reply.body.ok, false);
        assert.ok(reply.body.error.hint);
    }
});

test('refuses other websites', options, async () => {
    for (const path of ['/mcp', '/api/v1/get_state']) {
        assert.equal((await send('POST', path, '{}', { Origin: 'http://example.com' })).status, 403);
        assert.equal((await send('POST', path, '{}', { Host: 'example.com' })).status, 403);
        assert.equal((await send('POST', path, '{}', { 'User-Agent': 'Mozilla/5.0' })).status, 403);
    }
    const refused = await send('GET', '/api/v1/get_state', undefined, { Host: 'example.com' });
    assert.equal(refused.status, 403);
    assert.equal(refused.body.ok, false);
    assert.equal((await send('GET', '/api/v1/get_state')).status, 200);
    const long = await send('GET', '/api/v1/get_state', undefined, { 'X-Long': 'x'.repeat(4000) });
    assert.equal(long.status, 400);
});

test('accepts a request in many small parts and survives a lost connection', options, async () => {
    const { hostname } = new URL(base);
    const body = JSON.stringify({ duration_ms: 50 });
    const text = `POST /api/v1/measure HTTP/1.1\r\nHost: ${hostname}\r\nContent-Length: ${body.length}\r\n\r\n${body}`;
    const reply = await new Promise((resolve, reject) => {
        const socket = net.connect(80, hostname, async () => {
            socket.setNoDelay(true);
            for (let i = 0; i < text.length; i += 9) {
                socket.write(text.slice(i, i + 9));
                await sleep(3);
            }
        });
        let received = '';
        socket.on('data', data => { received += data; }).on('end', () => resolve(received)).on('error', reject);
    });
    assert.match(reply, /^HTTP\/1\.1 200 OK/);
    // More lost requests than there are places
    for (let i = 0; i < 6; i++) {
        await new Promise(resolve => {
            const waiting = JSON.stringify({ timeout_ms: 5000 });
            const socket = net.connect(80, hostname, () => {
                socket.write(`POST /api/v1/uart HTTP/1.1\r\nHost: ${hostname}\r\nContent-Length: ${waiting.length}\r\n\r\n${waiting}`);
                setTimeout(() => { socket.resetAndDestroy(); resolve(); }, 60);
            });
        });
    }
    await sleep(100);
    assert.equal((await call('uart')).status, 200);
});

test('several requests run at the same time, too many are refused', options, async () => {
    const replies = await Promise.all(Array.from({ length: 6 }, () => call('measure', { channels: ['D1'], duration_ms: 1000 })));
    assert.ok(replies.filter(reply => reply.status === 200).length >= 2);
    for (const reply of replies) assert.ok([200, 503].includes(reply.status));
    assert.ok(Math.max(...replies.map(reply => reply.ms)) < 1800);
    const [slow, fast] = await Promise.all([call('uart', { wait_for: 'never', timeout_ms: 1500 }), sleep(100).then(() => call('get_state'))]);
    assert.equal(slow.body.matched, false);
    assert.ok(fast.ms < 300);
});

test('pins change and are read back', options, async () => {
    const pins = [{ pin: 'D1', mode: 'out', level: 1 }, { pin: 'D4', mode: 'pwm', pwm_freq_hz: 20, pwm_duty: 25 }];
    const reply = await call('configure_pins', { pins });
    assert.equal(reply.body.pins.D1.level, 1);
    assert.ok(Math.abs(reply.body.pins.D4.pwm_freq_hz - 20) < 0.1);
    const { channels } = (await call('measure', { channels: ['D1', 'D4'], duration_ms: 1000 })).body;
    assert.equal(channels.D1.high_percent, 100);
    assert.ok(Math.abs(channels.D4.high_percent - 25) < 3, JSON.stringify(channels.D4));
    assert.ok(Math.abs(channels.D4.changes_seen - 40) < 4);
    const partial = await call('configure_pins', { pins: [{ pin: 'D1', level: 0 }, { pin: 'D2', mode: 'out' }] });
    assert.equal(partial.status, 400);
    assert.equal((await call('get_state')).body.pins.D1.level, 1);
});

test('the supply follows, stays within the limits and can be switched off', options, async t => {
    if (!original.power) return t.skip('No adjustable supply');
    const limit = original.limits.max_voltage;
    for (const voltage of [1.2, 2.5, 3.3].filter(value => value <= limit)) {
        const { body } = await call('set_power', { enabled: true, voltage, current_limit_ma: 100 });
        assert.ok(Math.abs(body.measured_voltage - voltage) < 0.15, JSON.stringify(body));
    }
    const refused = await call('set_power', { voltage: limit + 0.1 });
    assert.equal(refused.body.error.code, limit < 5 ? 'limit_exceeded' : 'invalid_value');
    assert.ok((await call('get_state')).body.power.adj.set_voltage <= limit);
    assert.equal((await call('set_power', { enabled: false })).body.enabled, false);
});

test('make_safe switches everything off', options, async () => {
    const { body } = await call('make_safe');
    assert.deepEqual(body.pins_set_to_input, original.limits.allowed_pins);
    const { pins } = (await call('get_state')).body;
    for (const pin of body.pins_set_to_input) assert.equal(pins[pin].mode, 'in');
});

test('limits need the web page and take effect at once', options, async () => {
    assert.equal((await call('limits', { max_voltage: 5 })).status, 403);
    const { max_voltage, ...rest } = original.limits;
    const low = { ...(max_voltage ? { max_voltage: 1.5 } : {}), allowed_pins: ['D1', 'D2'] };
    try {
        assert.equal((await call('limits', low, page)).status, 200);
        assert.equal((await call('configure_pins', { pins: [{ pin: 'D3', mode: 'in' }] })).status, 403);
        if (max_voltage) assert.equal((await call('set_power', { voltage: 1.8 })).status, 403);
    } finally {
        assert.deepEqual((await call('limits', original.limits, page)).body.limits, original.limits);
    }
});

test('Stop switches outputs off and blocks changes until the user allows them', options, async () => {
    const on = () => call('configure_pins', { pins: [{ pin: 'D1', mode: 'out', level: 1 }] });
    assert.equal((await on()).status, 200);
    if (original.power) assert.equal((await call('set_power', { enabled: true, voltage: 1.2 })).status, 200);
    assert.equal((await call('stop', { stopped: true })).status, 403);
    try {
        assert.deepEqual((await call('stop', { stopped: true }, page)).body.outputs_on, []);
        const refused = await on();
        assert.deepEqual([refused.status, refused.body.error.code], [403, 'stopped_by_user']);
        assert.match(refused.body.notice, original.power ? /D1, ADJ/ : /D1/);
        const { body } = await call('get_state');
        assert.deepEqual([body.stopped_by_user, body.pins.D1.mode, body.notice], [true, 'in', undefined]);
        if (original.power) assert.equal(body.power.adj.enabled, false);
        assert.equal((await call('make_safe')).status, 200);
    } finally {
        assert.equal((await call('stop', { stopped: false }, page)).body.stopped, false);
    }
    assert.equal((await on()).status, 200);
    // The longest possible list
    for (let i = 0; i < 26; i++) await call('uart', { send: '\"'.repeat(80), baud: i + 1 });
    const list = await call('activity', {}, page);
    assert.equal(list.status, 200);
    assert.equal(list.body.activity[0].tool, 'uart');
    assert.ok(list.body.activity.length >= 8 && list.body.activity.every(entry => entry.cut));
    await call('make_safe');
});

test('outputs go off when the agent stops calling', options, async () => {
    const minutes = await call('limits', { auto_off_minutes: 1 }, page);
    assert.equal(minutes.body.limits.auto_off_minutes, 1);
    try {
        await call('configure_pins', { pins: [{ pin: 'D1', mode: 'out', level: 1 }] });
        if (original.power) await call('set_power', { enabled: true, voltage: 1.2 });
        await sleep(55000);
        assert.equal((await call('get_state', {}, page)).body.pins.D1.mode, 'out');
        await sleep(6500);
        const { body } = await call('get_state');
        assert.deepEqual([body.pins.D1.mode, body.outputs_on_by_agents], ['in', []]);
        if (original.power) assert.equal(body.power.adj.enabled, false);
        assert.match(body.notice, /1 minute: D1/);
    } finally {
        await call('limits', original.limits, page);
    }
});

test('I2C, SPI and UART answer', options, async () => {
    assert.equal((await call('i2c', { action: 'scan' })).status, 200);
    assert.equal((await call('i2c', { action: 'read', address: '0x08', read_length: 1 })).body.error.code, 'no_ack');
    const spi = (await call('spi', { data: '9F', read_length: 256, speed_hz: 100000 })).body;
    assert.equal(spi.data.length, 512);
    assert.equal((await call('uart', { send: 'x', baud: 5 })).status, 400);
});

test('UART loop', { skip: (!base || !process.env.PICOLAB_TEST_UART_LOOP) && 'PICOLAB_TEST_UART_LOOP is not set' }, async () => {
    const text = Array.from({ length: 60 }, (_, i) => `line ${i} é`).join('\n') + '\nEND';
    const { body } = await call('uart', { send: text, wait_for: 'END', max_bytes: 2048 });
    assert.equal(body.text, text);
});

test('MCP: both protocol versions', options, async () => {
    const init = await send('POST', '/mcp', JSON.stringify({ jsonrpc: '2.0', id: 1, method: 'initialize', params: { protocolVersion: '2025-11-25', capabilities: {}, clientInfo: { name: 't', version: '1' } } }));
    assert.equal(init.body.result.serverInfo.name, 'picolab');
    const note = await send('POST', '/mcp', JSON.stringify({ jsonrpc: '2.0', method: 'notifications/initialized' }));
    assert.deepEqual([note.status, note.body], [202, null]);
    const version = '2026-07-28';
    const params = { name: 'get_state', arguments: {}, _meta: { 'io.modelcontextprotocol/protocolVersion': version, 'io.modelcontextprotocol/clientCapabilities': {} } };
    const reply = await send('POST', '/mcp', JSON.stringify({ jsonrpc: '2.0', id: 2, method: 'tools/call', params }),
        { 'MCP-Protocol-Version': version, 'Mcp-Method': 'tools/call', 'Mcp-Name': 'get_state', 'X-Long': 'x'.repeat(900) });
    assert.equal(JSON.parse(reply.body.result.content[0].text).ok, true);
});

test('long replies are sent at once', options, async () => {
    for (let i = 0; i < 5; i++) {
        const list = await send('POST', '/mcp', JSON.stringify({ jsonrpc: '2.0', id: i, method: 'tools/list' }));
        assert.equal(list.body.result.tools.length, 8);
        assert.ok(list.ms < 150, `took ${list.ms} ms`); // About 235 ms here, 2000 ms in Python, if lwIP only queues the reply
    }
});

test('hundreds of requests do not use up memory', options, async () => {
    for (let i = 0; i < 40; i++) {
        const replies = await Promise.all([send('GET', '/api/v1'), call('get_state'), call('set_power', { voltage: 77 }), send('GET', '/nothing')]);
        assert.deepEqual(replies.map(reply => reply.status), [200, 200, 400, 404]);
    }
});

after(async () => {
    if (!original) return;
    const { adj } = original.power || {};
    if (adj?.enabled && adj.set_voltage <= original.limits.max_voltage) {
        // With the command of the web page, so it does not count as an output of an agent
        for (const setting of [`voltage=${adj.set_voltage}`, `limit=${adj.current_limit_ma}`, 'state=on']) await send('GET', `/power?output=adj&${setting}`, undefined, page);
    }
});
