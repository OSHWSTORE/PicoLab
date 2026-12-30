const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

const source = fs.readFileSync(path.join(__dirname, '../html/uart-ansi.js'), 'utf8');
const context = {};
vm.runInNewContext(`${source}\nthis.create = createUartAnsiParser;`, context);
const plain = value => JSON.parse(JSON.stringify(value));

test('renders ESP32 colors across fragmented sequences and preserves resets', () => {
    const parser = context.create();
    assert.deepEqual(plain(parser.write('\x1b[3')), []);
    assert.deepEqual(plain(parser.write('1mE (10)')), [{ text: 'E (10)', style: { color: '#cd3131' } }]);
    assert.deepEqual(plain(parser.write('\x1b[0m plain\n')), [{ text: ' plain\n', style: {} }]);
});

test('supports 256-color, truecolor, background and style resets', () => {
    const parser = context.create();
    const result = parser.write('\x1b[1;4;38;5;196;48;2;1;2;3mX\x1b[22;24;39;49mY');
    assert.deepEqual(plain(result), [
        { text: 'X', style: { bold: true, underline: true, color: 'rgb(255, 0, 0)', backgroundColor: 'rgb(1, 2, 3)' } },
        { text: 'Y', style: {} }
    ]);
});

test('strips non-SGR controls, keeps text safe and resets after clear', () => {
    const parser = context.create();
    assert.deepEqual(plain(parser.write('\x1b]0;title\x1b\\\x1b[2J\x1b[32m<b>\r\n')),
        [{ text: '<b>\n', style: { color: '#0dbc79' } }]);
    parser.write('\x1b[3');
    parser.reset();
    assert.deepEqual(plain(parser.write('plain')), [{ text: 'plain', style: {} }]);
});
