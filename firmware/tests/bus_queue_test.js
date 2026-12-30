const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

function createQueue(fetch) {
    const listeners = new Set();
    const window = {
        addEventListener(type, listener) { if (type === 'pico-bus-rx') listeners.add(listener); },
        removeEventListener(type, listener) { if (type === 'pico-bus-rx') listeners.delete(listener); },
        emit(detail) { for (const listener of listeners) listener({ detail }); }
    };
    const source = fs.readFileSync(path.join(__dirname, '../html/app.js'), 'utf8');
    const start = source.indexOf('// The firmware has one shared pending event');
    const end = source.indexOf('function initBusMaster', start);
    assert.ok(start >= 0 && end > start);
    const context = {
        window, fetch: (...args) => fetch(window, ...args), setTimeout, clearTimeout,
        DEVICE_HEADERS: { 'X-PicoLab': '1' }, AbortController, URLSearchParams, Math, formatBusPayload: payload => JSON.stringify(payload)
    };
    vm.runInNewContext(`${source.slice(start, end)}\nthis.request = requestBusWithEvent;`, context);
    const logger = { addRow() {} };
    return (busType, action, options = {}) => context.request({
        busType, url: `/${busType}?action=${action}`, operation: action,
        requestText: action, logger, ...options
    });
}

test('serializes both buses and ignores a response with the wrong id', async () => {
    const sent = [];
    const request = createQueue((window, url) => {
        const query = new URLSearchParams(url.split('?')[1]);
        const bus = url.startsWith('/i2c') ? 'i2c' : 'spi';
        const id = Number(query.get('id'));
        sent.push(bus);
        window.emit({ bus, id: id + 1, rx: 'BAD' });
        setTimeout(() => window.emit({ bus, id, rx: bus }), 10);
        return Promise.resolve({ ok: true, json: async () => ({ status: 'ok' }) });
    });
    const first = request('i2c', 'read');
    const second = request('spi', 'read');
    assert.deepEqual(sent, []);
    assert.equal((await first).rx, 'i2c');
    assert.equal((await second).rx, 'spi');
    assert.deepEqual(sent, ['i2c', 'spi']);
});

test('stopped queued work is not sent', async () => {
    const sent = [];
    const request = createQueue((window, url) => {
        const id = Number(new URLSearchParams(url.split('?')[1]).get('id'));
        sent.push(url);
        setTimeout(() => window.emit({ bus: 'i2c', id }), 20);
        return Promise.resolve({ ok: true, json: async () => ({ status: 'ok' }) });
    });
    const first = request('i2c', 'scan');
    const controller = new AbortController();
    const second = request('i2c', 'write', { signal: controller.signal });
    controller.abort();
    await first;
    await assert.rejects(second, /Stopped/);
    assert.equal(sent.length, 1);
});

test('sets up the requested baud immediately before a manual transaction', async () => {
    const actions = [];
    const request = createQueue((window, url) => {
        const query = new URLSearchParams(url.split('?')[1]);
        actions.push(`${query.get('action')}:${query.get('baud') || ''}`);
        setTimeout(() => window.emit({ bus: 'spi', id: Number(query.get('id')) }), 0);
        return Promise.resolve({ ok: true, json: async () => ({ status: 'ok' }) });
    });
    await request('spi', 'read', { baud: '5000000' });
    await request('spi', 'read', { baud: '5000000' });
    assert.deepEqual(actions, ['setup:5000000', 'read:', 'read:']);
});

test('reports device bus errors instead of treating them as successful', async () => {
    const request = createQueue((window, url) => {
        const id = Number(new URLSearchParams(url.split('?')[1]).get('id'));
        setTimeout(() => window.emit({ bus: 'i2c', id, err: -1, msg: 'I2C read failed' }), 0);
        return Promise.resolve({ ok: true, json: async () => ({ status: 'ok' }) });
    });

    await assert.rejects(request('i2c', 'read'), /I2C read failed/);
});

test('reports a device-side queue rejection instead of waiting for an event', async () => {
    const request = createQueue(() => Promise.resolve({ ok: true, json: async () => ({ error: 'Bus queue full' }) }));
    await assert.rejects(request('i2c', 'read'), /Bus queue full/);
});
