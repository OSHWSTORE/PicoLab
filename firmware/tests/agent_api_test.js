const { test, before, after } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const root = path.join(__dirname, '..');
const toolsFile = path.join(root, 'html/agent-tools.json');
const tools = JSON.parse(fs.readFileSync(toolsFile, 'utf8')).tools;
let directory, program;

before(() => {
    directory = fs.mkdtempSync(path.join(os.tmpdir(), 'picolab-agent-'));
    program = path.join(directory, 'host');
    const build = spawnSync('cc', ['-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
        '-DPICOLAB_HW_TARGET=HW_PICOLAB_REV2', `-I${root}`, '-o', program,
        path.join(__dirname, 'agent_api_host.c'), path.join(root, 'agent_api.c'), path.join(root, 'agent_watch.c'), path.join(root, 'json.c'), '-lm'], { encoding: 'utf8' });
    assert.equal(build.status, 0, build.stderr);
});
after(() => fs.rmSync(directory, { recursive: true }));

// Runs one session. Requests are [tool, body, {page, headers}], strings change the fake hardware.
function run(...steps) {
    const input = steps.map(step => typeof step === 'string' ? `!${step}` : [step[0], step[2]?.page ? '1' : '0',
        (step[2]?.headers || []).join('|'), typeof step[1] === 'string' ? step[1] : JSON.stringify(step[1])].join('\t')).join('\n') + '\n';
    const result = spawnSync(program, [], { input, encoding: 'utf8', env: { ...process.env, TOOLS: toolsFile } });
    assert.equal(result.status, 0, result.stderr);
    const replies = result.stdout.split('\x1e').slice(0, -1).map(line => {
        const [status, text] = [line.slice(0, line.indexOf('\t')), line.slice(line.indexOf('\t') + 1)];
        return { status: Number(status), body: text ? JSON.parse(text) : null };
    });
    replies.description = replies.pop().body;
    return replies;
}
const pins = (...list) => ['configure_pins', { pins: list }];

test('get_state reports everything and leaves out old readings during a capture', () => {
    const [idle, busy] = run(['get_state', {}], 'capture 1', ['get_state', {}]);
    assert.equal(idle.status, 200);
    assert.equal(idle.body.ok, true);
    assert.deepEqual(Object.keys(idle.body.pins), ['D1', 'D2', 'D3', 'D4', 'D5', 'D6', 'D7', 'D8']);
    assert.deepEqual(idle.body.limits, { max_voltage: 3.3, max_current_ma: 500, allowed_pins: Object.keys(idle.body.pins), auto_off_minutes: 10 });
    assert.equal(idle.body.power.adj.set_voltage, 1.1);
    assert.equal(busy.body.analog_v.A1, null);
    assert.ok(busy.body.note && !('measured_voltage' in busy.body.power.adj));
});

test('pins are checked completely before any of them changes', () => {
    const bad = [
        [pins({ pin: 'D1', mode: 'out', level: 1 }, { pin: 'D9', mode: 'in' }), 'pins[1].pin'],
        [pins({ pin: 'D1', mode: 'out', level: 1 }, { pin: 'D2', mode: 'out' }), 'pins[1].level'],
        [pins({ pin: 'D1', mode: 'out', level: 2 }), 'pins[0].level'],
        [pins({ pin: 'D1', mode: 'output', level: 1 }), 'pins[0].mode'],
        [pins({ pin: 'D1', levle: 1 }), 'pins[0].levle'],
        [pins({ pin: 'D1', level: 1 }), 'pins[0].level'],
        [pins({ pin: 'D1', mode: 'pwm' }), 'pins[0].pwm_duty'],
        [pins({ pin: 'D1', mode: 'pwm', pwm_duty: 101 }), 'pins[0].pwm_duty'],
        [pins({ pin: 'D1', drive_ma: 6 }), 'pins[0].drive_ma'],
        [pins({ pin: 'D1', mode: 'pwm', pwm_freq_hz: 5, pwm_duty: 50 }), 'pins[0].pwm_freq_hz'],
        [pins({ pin: 'D1', mode: 'in' }, { pin: 'D1', mode: 'in' }), 'pins'],
        [pins(), 'pins'], [['configure_pins', {}], 'pins'], [['configure_pins', { pins: 'D1' }], 'pins']
    ];
    const replies = run(...bad.map(([step]) => step), 'counts');
    bad.forEach(([, field], i) => {
        assert.equal(replies[i].status, 400, JSON.stringify(replies[i]));
        assert.equal(replies[i].body.ok, false);
        assert.equal(replies[i].body.error.field, field);
        assert.ok(replies[i].body.error.allowed);
    });
    assert.equal(replies.at(-1).body.pins, 0);
});

test('pins change together, and settings left out stay', () => {
    const [first, second, conflict, both, probe, reserved] = run(
        pins({ pin: 'D1', mode: 'out', level: 1, pull: 'up' }, { pin: 'D3', mode: 'pwm', pwm_freq_hz: 5000, pwm_duty: 25 }),
        pins({ pin: 'D1', level: 0 }, { pin: 'D3', pwm_duty: 50 }),
        pins({ pin: 'D5', mode: 'pwm', pwm_freq_hz: 100, pwm_duty: 1 }),
        pins({ pin: 'D5', mode: 'pwm', pwm_freq_hz: 100, pwm_duty: 1 }, { pin: 'D3', pwm_freq_hz: 100 }),
        'probe 1', pins({ pin: 'D2', mode: 'in' }), 'reserved 8', pins({ pin: 'D1', mode: 'in' }));
    assert.deepEqual(first.body.pins.D1, { mode: 'out', level: 1, pull: 'up', drive_ma: 4 });
    assert.deepEqual(second.body.pins.D3, { mode: 'pwm', pwm_duty: 50, pwm_freq_hz: 5000, pull: 'none', drive_ma: 4 });
    assert.equal(second.body.pins.D1.level, 0);
    assert.equal(conflict.body.error.code, 'pwm_conflict');
    assert.equal(both.status, 200);
    assert.equal(probe.body.error.code, 'in_use');
    assert.equal(reserved.status, 409);
});

test('the power supply never goes above the limits and reports what it measures', () => {
    const [high, impossible, low, step, current, empty, text, counts] = run(
        ['set_power', { enabled: true, voltage: 5 }], ['set_power', { voltage: 99 }], ['set_power', { voltage: 0.5 }],
        ['set_power', { current_limit_ma: 120 }], ['set_power', { current_limit_ma: 550 }], ['set_power', {}],
        ['set_power', { voltage: '3.3' }], 'counts');
    assert.equal(high.status, 403);
    assert.equal(high.body.error.code, 'limit_exceeded');
    assert.match(high.body.error.hint, /user/);
    for (const reply of [impossible, low, step, empty, text]) assert.equal(reply.status, 400, JSON.stringify(reply));
    assert.equal(current.status, 403);
    assert.equal(counts.body.power, 0);

    const [on, sagging, stored, off, failed] = run(
        ['set_power', { enabled: true, voltage: 3.3, current_limit_ma: 200 }], 'load 50', ['set_power', { voltage: 3 }],
        'volts 5000', ['set_power', { enabled: true }], ['set_power', { enabled: false }], 'regulator 0', ['set_power', { enabled: false }]);
    assert.equal(on.body.measured_voltage, 3.3);
    assert.equal(on.body.enabled, true);
    assert.equal(on.body.warning, undefined);
    assert.ok(sagging.body.warning);
    assert.equal(stored.body.error.field, 'voltage');
    assert.equal(off.body.enabled, false);
    assert.equal(failed.status, 502);
});

test('measure returns statistics and refuses unknown channels and running captures', () => {
    const [all, some, unknown, long, busy, digital] = run(['measure', {}], ['measure', { channels: ['A2', 'ADJ_MA'], duration_ms: 100 }],
        ['measure', { channels: ['A9'] }], ['measure', { duration_ms: 60000 }], 'capture 1',
        ['measure', { channels: ['A1'] }], ['measure', { channels: ['D1'] }]);
    assert.equal(Object.keys(all.body.channels).length, 16);
    assert.deepEqual([some.body.channels.A2.min, some.body.channels.A2.max, some.body.channels.A2.unit], [1, 1.5, 'V']);
    assert.ok(some.body.samples > 40 && Math.abs(some.body.channels.A2.average - 1.25) < 0.02);
    assert.equal(unknown.status, 400);
    assert.equal(long.body.error.field, 'duration_ms');
    assert.equal(busy.status, 409);
    assert.equal(digital.status, 200);
});

test('I2C explains missing devices and stuck lines', () => {
    const [scan, read, missing, address, shifted, hex, needless, stuck] = run(['i2c', { action: 'scan' }],
        ['i2c', { action: 'write_read', address: '0x3C', data: '0x10', read_length: 3 }], ['i2c', { action: 'read', address: 80, read_length: 1 }],
        ['i2c', { action: 'read', read_length: 1 }], ['i2c', { action: 'read', address: '0x78', read_length: 1 }],
        ['i2c', { action: 'write', address: 60, data: '1' }], ['i2c', { action: 'write', address: 60, data: '10', read_length: 2 }],
        'sda 0', ['i2c', { action: 'scan' }]);
    assert.match(missing.body.error.hint, /VTAR/);
    assert.deepEqual(scan.body.found, ['0x3C']);
    assert.equal(read.body.data, '101112');
    assert.equal(missing.body.error.code, 'no_ack');
    assert.match(shifted.body.error.hint, /7-bit/);
    for (const reply of [address, shifted, hex, needless]) assert.equal(reply.status, 400);
    assert.equal(stuck.body.error.code, 'bus_stuck');
});

test('SPI returns data and points out constant bytes', () => {
    const [id, both, cs, none] = run(['spi', { data: '9F', read_length: 3 }], ['spi', { data: '01,02', full_duplex: true }],
        ['spi', { data: '01', cs: 'D9' }], ['spi', {}]);
    assert.equal(id.body.data, 'FFFFFF');
    assert.ok(id.body.hint);
    assert.equal(both.body.received_while_sending, '0102');
    assert.equal(cs.body.error.field, 'cs');
    assert.equal(none.status, 400);
});

test('UART waits for text, keeps the rest and reports what was lost', () => {
    const [matched, rest, timeout, , both, partial, end, binary, lost, long] = run('receive old OK~', 'answer AT~OK~more',
        ['uart', { send: 'AT\r', wait_for: 'OK\n' }], ['uart', {}], ['uart', { wait_for: 'never', timeout_ms: 50 }], 'counts',
        ['uart', { send: 'a', send_hex: '00' }], 'receive ab`', ['uart', {}], 'receive ^', ['uart', {}], 'receive ^^', ['uart', {}],
        'flood 5000', ['uart', { max_bytes: 10 }], ['uart', { send: 'x'.repeat(1000), baud: 300 }]);
    assert.deepEqual(matched.body, { ok: true, matched: true, bytes: 6, text: 'AT\nOK\n', unread_bytes: 4, discarded_old_bytes: 7, baud: 115200 });
    assert.equal(rest.body.text, 'more');
    assert.equal(timeout.body.matched, false);
    assert.equal(both.status, 400);
    assert.deepEqual([partial.body.text, end.body.text], ['ab', 'é']);
    assert.equal(binary.body.hex, 'A9A9');
    assert.deepEqual([lost.body.lost_bytes, lost.body.text.length], [904, 10]);
    assert.equal(long.body.error.field, 'send');
    run('concurrent');
});

test('make_safe switches off even when the supply does not answer', () => {
    const on = pins({ pin: 'D1', mode: 'out', level: 1 });
    const [, safe, , failed, state] = run(on, ['make_safe', {}], on, 'regulator 0', ['make_safe', {}], ['get_state', {}]);
    assert.equal(safe.body.pins_set_to_input.length, 8);
    assert.equal(safe.body.adj_off, true);
    assert.equal(failed.status, 502);
    assert.equal(state.body.pins.D1.mode, 'in');
});

test('only the web page can change the limits, and they survive a restart', () => {
    const page = { page: true }, low = { max_voltage: 1.8, max_current_ma: 100, allowed_pins: ['D1'], auto_off_minutes: 90 };
    const [refused, set, volts, pin, invalid, , broken, stuck] = run(['limits', low], ['limits', low, page], 'reload',
        ['set_power', { voltage: 2 }], pins({ pin: 'D2', mode: 'in' }), ['limits', { max_voltage: 6 }, page], ['make_safe', {}],
        'break_record', 'reload', ['get_state', {}], 'stuck_flash 1', ['limits', low, page]);
    assert.equal(refused.status, 403);
    assert.deepEqual(set.body.limits, low);
    assert.equal(volts.body.error.code, 'limit_exceeded');
    assert.equal(pin.body.error.code, 'not_allowed');
    assert.equal(invalid.status, 400);
    assert.equal(broken.body.limits.max_voltage, 3.3);
    assert.equal(stuck.status, 502);
});

const page = { page: true };

test('outputs of an agent go off when it stops calling, those of the user stay', () => {
    const on = [pins({ pin: 'D1', mode: 'out', level: 1 }, { pin: 'D2', mode: 'pwm', pwm_duty: 50 }), ['set_power', { enabled: true, voltage: 3 }]];
    const [, , kept, seen, gone, told, once] = run('user_pin 4', ...on, 'minutes 9', ['get_state', {}], 'minutes 9', ['get_state', {}, page],
        'minutes 2', ['get_state', {}, page], ['measure', { channels: ['D1'] }], ['get_state', {}]);
    assert.deepEqual(kept.body.outputs_on_by_agents, ['D1', 'D2', 'ADJ']);
    assert.deepEqual(seen.body.outputs_on_by_agents, ['D1', 'D2', 'ADJ']); // The page looking does not count
    assert.deepEqual([gone.body.pins.D1.mode, gone.body.pins.D2.mode, gone.body.pins.D5.mode, gone.body.power.adj.enabled], ['in', 'in', 'out', false]);
    assert.deepEqual(gone.body.outputs_on_by_agents, []);
    assert.equal(gone.body.notice, undefined);
    assert.match(told.body.notice, /10 minutes: D1, D2, ADJ\./);
    assert.equal(once.body.notice, undefined);

    const [, , taken] = run(...on, 'user_pin 0', 'user_power 1', 'minutes 20', ['get_state', {}, page]);
    assert.deepEqual([taken.body.pins.D1.mode, taken.body.pins.D2.mode, taken.body.power.adj.enabled], ['out', 'in', true]);
    // Only asking for what is on already does not take it over from the user, changing it does
    const [, same, , changed] = run('user_power 1', ['set_power', { enabled: true }], ['get_state', {}], ['set_power', { voltage: 2 }], ['get_state', {}]);
    assert.deepEqual([same.body.outputs_on_by_agents, changed.body.outputs_on_by_agents], [[], ['ADJ']]);
    const [, cs, safe, after] = run(['spi', { data: '01', cs: 'D3' }], ['get_state', {}], ['make_safe', {}], ['get_state', {}]);
    assert.deepEqual([cs.body.outputs_on_by_agents, after.body.outputs_on_by_agents], [['D3'], []]);
    assert.equal(safe.body.notice, undefined);
});

test('the time can be changed or switched off, and reserved outputs wait', () => {
    const on = [pins({ pin: 'D1', mode: 'out', level: 1 }), ['set_power', { enabled: true, voltage: 3 }]];
    const [, , , never, , , short] = run(['limits', { auto_off_minutes: 0 }, page], ...on, 'minutes 3000', ['get_state', {}, page],
        ['limits', { auto_off_minutes: 1 }, page], 'minutes 2', ['set_power', { voltage: 9 }], ['limits', { auto_off_minutes: 1441 }, page]);
    assert.deepEqual(never.body.outputs_on_by_agents, ['D1', 'ADJ']);
    assert.match(run(['limits', { auto_off_minutes: 1 }, page], ...on, 'minutes 2', ['set_power', { voltage: 9 }])[3].body.notice, /1 minute: D1, ADJ/);
    assert.equal(short.status, 400);

    const [, , waiting, done] = run(...on, 'reserved 8', 'minutes 11', ['get_state', {}, page], 'reserved 0', 'minutes 1', ['get_state', {}, page]);
    assert.deepEqual([waiting.body.outputs_on_by_agents, done.body.outputs_on_by_agents], [['D1'], []]);
    const [, , probe] = run(...on, 'probe 0', 'minutes 11', ['get_state', {}, page]);
    assert.deepEqual(probe.body.pins.D1, { used_by: 'debug probe' });
    assert.deepEqual(probe.body.outputs_on_by_agents, []);
    // A supply that does not answer is tried again until it is off
    const [, , stuck, off] = run(...on, 'regulator 0', 'minutes 12', ['activity', {}, page], 'regulator 1', 'minutes 1', ['activity', {}, page]);
    assert.deepEqual(stuck.body.outputs_on, ['ADJ']);
    assert.equal(stuck.body.activity.filter(entry => entry.error).length, 1);
    assert.deepEqual([off.body.outputs_on, off.body.activity[0].switched_off], [[], ['ADJ']]);
});

test('Stop switches outputs off and lets agents only read', () => {
    const on = pins({ pin: 'D1', mode: 'out', level: 1 });
    const [, , refused, stopped, blocked, blockedPower, uart, reads, measured, safe, state, allowed, again] = run(on, ['set_power', { enabled: true, voltage: 3 }],
        ['stop', { stopped: true }], ['stop', { stopped: true }, page], on, ['set_power', { enabled: true }, page], ['uart', {}],
        modern('tools/call', { name: 'get_state' }), ['measure', { channels: ['D1'] }], ['make_safe', {}], ['get_state', {}],
        ['stop', { stopped: false }, page], on);
    assert.equal(refused.body.error.code, 'not_allowed');
    assert.deepEqual([stopped.body.stopped, stopped.body.outputs_on], [true, []]);
    for (const reply of [blocked, blockedPower, uart]) assert.deepEqual([reply.status, reply.body.error.code], [403, 'stopped_by_user']);
    assert.match(blocked.body.notice, /pressed Stop.*D1, ADJ\./);
    assert.equal(JSON.parse(reads.body.result.content[0].text).stopped_by_user, true);
    for (const reply of [measured, safe, state]) assert.equal(reply.status, 200);
    assert.deepEqual([state.body.pins.D1.mode, state.body.power.adj.enabled], ['in', false]);
    assert.equal(allowed.body.stopped, false);
    assert.equal(again.status, 200);
    const [, , failed, , later] = run(on, ['set_power', { enabled: true, voltage: 3 }], 'regulator 0', ['stop', { stopped: true }, page],
        ['stop', {}, page], 'regulator 1', 'minutes 1', ['activity', {}, page]);
    assert.equal(failed.status, 502);
    assert.deepEqual([later.body.stopped, later.body.outputs_on], [true, []]);
});

test('the activity list shows what agents did', () => {
    const long = { send: 'é'.repeat(300) };
    const [, , , , , , , list, hidden] = run(['get_state', {}, page], ['get_state', {}], ['get_state', {}], modern('tools/call', { name: 'get_state' }),
        ['set_power', { voltage: 5 }], ['uart', long], ['get_stat', {}], ['activity', {}, page], ['activity', {}]);
    const [uart, power, mcp, http, ...rest] = list.body.activity;
    assert.equal(rest.length, 0);
    assert.ok(uart.cut && uart.arguments.startsWith('{"send":"éé') && !uart.arguments.includes('\ufffd'));
    assert.deepEqual([power.tool, power.arguments, power.error], ['set_power', '{"voltage":5}', 'limit_exceeded']);
    assert.deepEqual([mcp.by, mcp.count, http.by, http.count], ['mcp', undefined, 'http', 2]);
    assert.equal(hidden.status, 403);
    const many = run(...Array.from({ length: 60 }, (_, i) => ['set_power', { voltage: 10 + i }]), ['activity', {}, page]).at(-1).body.activity;
    assert.equal(many.length, 24);
    assert.equal(many[0].arguments, '{"voltage":69}');
});

test('broken requests get a clear answer', () => {
    const [name, json, list, extra] = run(['get_stat', {}], ['get_state', '{"a":'], ['get_state', '[]'], ['get_state', { verbose: true }]);
    assert.equal(name.status, 404);
    assert.match(name.body.error.allowed, /get_state, configure_pins/);
    assert.equal(json.body.error.code, 'invalid_json');
    assert.equal(list.status, 400);
    assert.equal(extra.body.error.field, 'verbose');
});

const rpc = (method, params, id = 1) => ({ jsonrpc: '2.0', id, method, params });
const V = '2026-07-28';
const meta = { 'io.modelcontextprotocol/protocolVersion': V, 'io.modelcontextprotocol/clientCapabilities': {} };
const modern = (method, params = {}, headers = [V, method, params.name]) => ['mcp', rpc(method, { ...params, _meta: meta }), { headers }];
const legacy = (method, params, version = '2025-11-25') => ['mcp', rpc(method, params), { headers: [version] }];

test('MCP: current protocol', () => {
    const [discover, list, call, failed, encoded, unknownTool, hidden, unknown, mismatch, name, missing, version, quotes] = run(
        modern('server/discover'), modern('tools/list'), modern('tools/call', { name: 'get_state', arguments: {} }),
        modern('tools/call', { name: 'set_power', arguments: { voltage: 5 } }),
        modern('tools/call', { name: 'make_safe' }, [V, 'tools/call', '=?base64?bWFrZV9zYWZl?=']),
        modern('tools/call', { name: 'nope' }), modern('tools/call', { name: 'limits' }), modern('nope'), modern('tools/list', {}, [V, 'ping']),
        modern('tools/call', { name: 'get_state' }, [V, 'tools/call', 'make_safe']),
        ['mcp', rpc('tools/list', {}), { headers: [V, 'tools/list'] }],
        ['mcp', rpc('tools/list', { _meta: { ...meta, 'io.modelcontextprotocol/protocolVersion': '2030-01-01' } }), { headers: ['2030-01-01', 'tools/list'] }],
        'receive a"b\\c~é', modern('tools/call', { name: 'uart' }));
    assert.deepEqual(discover.body.result.supportedVersions, [V]);
    assert.equal(discover.body.result.resultType, 'complete');
    assert.equal(discover.body.result._meta['io.modelcontextprotocol/serverInfo'].name, 'picolab');
    assert.deepEqual(list.body.result.tools, tools);
    assert.ok(list.body.result.ttlMs && list.body.result.cacheScope);
    assert.equal(call.body.result.isError, false);
    assert.equal(JSON.parse(call.body.result.content[0].text).device.serial, 'TEST');
    assert.equal(failed.status, 200);
    assert.equal(failed.body.result.isError, true);
    const text = JSON.parse(failed.body.result.content[0].text);
    assert.deepEqual([text.ok, text.error.code], [false, 'limit_exceeded']);
    assert.equal(encoded.body.result.isError, false);
    for (const reply of [unknownTool, hidden]) assert.equal(reply.body.error.code, -32602);
    assert.deepEqual([unknown.status, unknown.body.error.code], [404, -32601]);
    for (const reply of [mismatch, name]) assert.deepEqual([reply.status, reply.body.error.code], [400, -32020]);
    assert.deepEqual([missing.status, missing.body.error.code], [400, -32602]);
    assert.deepEqual([version.status, version.body.error.code], [400, -32022]);
    assert.deepEqual(version.body.error.data, { supported: [V], requested: '2030-01-01' });
    assert.equal(JSON.parse(quotes.body.result.content[0].text).text, 'a"b\\c\né');
});

test('MCP: earlier protocol versions', () => {
    const [init, other, note, ping, list, unknown, version, parse, batch, id] = run(
        ['mcp', rpc('initialize', { protocolVersion: '2025-06-18', capabilities: {} }, 'x"1')],
        ['mcp', rpc('initialize', { protocolVersion: '2024-11-05', capabilities: {} })],
        ['mcp', { jsonrpc: '2.0', method: 'notifications/initialized' }], legacy('ping'), legacy('tools/list'), legacy('resources/list'),
        legacy('ping', {}, '1999-01-01'), ['mcp', '{'], ['mcp', '[]'], ['mcp', { jsonrpc: '2.0', id: {}, method: 'ping' }]);
    assert.equal(init.body.result.protocolVersion, '2025-06-18');
    assert.equal(init.body.id, 'x"1');
    assert.ok(init.body.result.instructions && init.body.result.capabilities.tools);
    assert.equal(other.body.result.protocolVersion, '2025-11-25');
    assert.deepEqual([note.status, note.body], [202, null]);
    assert.deepEqual(ping.body, { jsonrpc: '2.0', id: 1, result: {} });
    assert.deepEqual(list.body.result, { tools });
    assert.deepEqual([unknown.status, unknown.body.error.code], [200, -32601]);
    assert.equal(version.status, 400);
    assert.equal(parse.body.error.code, -32700);
    for (const reply of [batch, id]) assert.equal(reply.body.error.code, -32600);
});

test('damaged JSON never confuses the reader', () => {
    const text = JSON.stringify({ pins: [{ pin: 'D1', mode: 'out', level: 1.5e0, pull: 'é\u0001\ud83d\ude00' }], a: [true, false, null, -0.5] });
    const steps = [];
    for (let i = 0; i < text.length; i++) {
        steps.push(['configure_pins', text.slice(0, i)]);
        for (const c of '"\\{}[],:0-e') steps.push(['configure_pins', text.slice(0, i) + c + text.slice(i + 1)]);
    }
    steps.push(['configure_pins', '['.repeat(5000)], ['configure_pins', '{"pins":' + '['.repeat(100) + ']'.repeat(100) + '}']);
    for (const reply of run(...steps)) assert.ok(reply.status === 400, JSON.stringify(reply));
});

test('the tool descriptions match the firmware', () => {
    const { description } = run(['get_state', {}]);
    assert.deepEqual(description.tools, tools);
    assert.deepEqual(tools.map(tool => tool.name), ['get_state', 'configure_pins', 'set_power', 'measure', 'i2c', 'spi', 'uart', 'make_safe']);
    // Every described argument must be known: an unknown one would be reported by its name
    for (const tool of tools) {
        const known = Object.keys(tool.inputSchema.properties);
        const [reply] = run([tool.name, { '?': 1 }]);
        assert.equal(reply.body.error.allowed, known.join(', ') || 'no fields');
    }
    const pin = run(pins({ '?': 1 }))[0];
    assert.equal(pin.body.error.allowed, Object.keys(tools[1].inputSchema.properties.pins.items.properties).join(', '));
});
