const { test } = require('node:test');
const assert = require('node:assert/strict');

const device = process.env.PICOLAB_TEST_URL;

test('UART POST returns a success response without transmitting bytes', { skip: !device }, async () => {
    const response = await fetch(new URL('/uart_tx', device), {
        method: 'POST',
        body: '',
        signal: AbortSignal.timeout(10000)
    });
    assert.equal(response.status, 200);
    assert.deepEqual(await response.json(), { status: 'ok' });
});
