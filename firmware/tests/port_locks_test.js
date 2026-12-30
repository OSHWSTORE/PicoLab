const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

function createLocks() {
    const source = fs.readFileSync(path.join(__dirname, '../html/port-locks.js'), 'utf8');
    const context = { window: { dispatchEvent() {} }, Event: class Event {} };
    vm.runInNewContext(`${source}\nthis.locks = portLocks; this.run = withPortLock;`, context);
    return context;
}

test('reservations are atomic and independent across interfaces', () => {
    const { locks } = createLocks();
    const uart = { label: 'UART slot' };
    const automation = { label: 'Automation' };
    assert.equal(locks.acquire(['uart'], uart), null);
    const conflict = locks.acquire(['i2c', 'uart'], automation);
    assert.equal(conflict.port, 'uart');
    assert.equal(locks.owner('i2c'), undefined);
    assert.equal(locks.acquire(['spi'], automation), null);
    locks.release(uart);
    assert.equal(locks.acquire(['uart', 'i2c'], automation), null);
    locks.release(automation);
    assert.equal(locks.owner('uart'), undefined);
    assert.equal(locks.owner('spi'), undefined);
});

test('a one-shot operation holds its interface through completion and failure', async () => {
    const { locks, run } = createLocks();
    let finish;
    const pending = run('uart', 'manual send', () => new Promise(resolve => { finish = resolve; }));
    await assert.rejects(run('uart', 'automation', async () => {}), /manual send/);
    assert.equal(locks.owner('uart').label, 'manual send');
    finish();
    await pending;
    assert.equal(locks.owner('uart'), undefined);
    await assert.rejects(run('uart', 'manual send', async () => { throw new Error('failed'); }), /failed/);
    assert.equal(locks.owner('uart'), undefined);
});

test('GPIO and power reservations conflict with manual controls independently', async () => {
    const { locks, run } = createLocks();
    const automation = { label: 'Automation' };
    assert.equal(locks.acquire(['gpio', 'power'], automation), null);
    await assert.rejects(run('gpio', 'GPIO manual control', async () => {}), /Automation/);
    await assert.rejects(run('power', 'Power manual control', async () => {}), /Automation/);
    assert.equal(await run('spi', 'SPI manual control', async () => 'ok'), 'ok');
    locks.release(automation);
    assert.equal(await run('gpio', 'GPIO manual control', async () => 'ok'), 'ok');
    assert.equal(await run('power', 'Power manual control', async () => 'ok'), 'ok');
});
