const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '../html/automation.js'), 'utf8');
const colorSource = fs.readFileSync(path.join(__dirname, '../html/automation-editor.js'), 'utf8');
const context = {};
vm.runInNewContext(`${source}\nthis.editor = {
    examples: AUTOMATION_EXAMPLES,
    snippets: AUTOMATION_SNIPPETS,
    check: checkAutomationSyntax,
    closeGuard: createAutomationCloseGuard,
    ports: findAutomationPorts,
    csv: automationCsv,
    scripts: createAutomationScripts,
    body: automationBody,
    globals: AUTOMATION_GLOBALS
};`, context);

test('automation close confirmation cancels safely and approves one close', () => {
    const buttons = {};
    const dialog = {
        open: false,
        querySelector(selector) {
            return buttons[selector] ||= { addEventListener(_type, fn) { this.click = fn; } };
        },
        addEventListener(type, fn) { this[`on${type}`] = fn; },
        showModal() { this.open = true; },
        close() { this.open = false; }
    };
    let dirty = false, closes = 0;
    const guard = context.editor.closeGuard(dialog, () => dirty);
    const closeWindow = () => { if (guard(closeWindow)) closes++; };
    assert.equal(guard(closeWindow), true);
    dirty = true;
    assert.equal(guard(closeWindow), false);
    assert.equal(dialog.open, true);
    buttons['.automation-close-cancel'].click();
    assert.equal(closes, 0);
    assert.equal(guard(closeWindow), false);
    dialog.oncancel({ preventDefault() {} });
    assert.equal(closes, 0);
    assert.equal(guard(closeWindow), false);
    dialog.onkeydown({ key: 'Escape', preventDefault() {} });
    assert.equal(dialog.open, false);
    assert.equal(guard(closeWindow), false);
    buttons['.automation-close-confirm'].click();
    assert.equal(closes, 1);
    assert.equal(guard(closeWindow), false);
});

test('all built-in examples and snippets are valid scripts', () => {
    for (const [name, script] of Object.entries(context.editor.examples)) {
        assert.equal(context.editor.check(script), null, name);
    }
    for (const [name, script] of Object.entries(context.editor.snippets)) {
        assert.equal(context.editor.check(script), null, name);
    }
});

test('syntax check permits top-level await and reports invalid code without executing it', () => {
    assert.equal(context.editor.check('await i2c.scan(); throw new Error("not executed");'), null);
    assert.equal(typeof context.editor.check('const value = ;'), 'string');
    assert.equal(typeof context.editor.check('await i2c.scan('), 'string');
});

test('color previews identify valid CSS literals without matching partial hex values', () => {
    const colorContext = {};
    vm.runInNewContext(`${colorSource}\nthis.find = findAutomationColors;`, colorContext);
    const script = "'#abc' '#1234' '#12ab34' '#12ab34ee' '#12345' '#123456zzz' rgb(1, 2, 3) hsl(20 30% 40% / .5)";
    const colors = colorContext.find(script, value => !value.includes('zzz'));
    assert.deepEqual(Array.from(colors, item => item.value),
        ['#abc', '#1234', '#12ab34', '#12ab34ee', 'rgb(1, 2, 3)', 'hsl(20 30% 40% / .5)']);
    for (const color of colors) assert.equal(script.slice(color.from, color.from + color.value.length), color.value);
});

test('color replacement keeps original alpha, including percent and short hex', () => {
    const colorContext = {};
    vm.runInNewContext(`${colorSource}\nthis.replace = automationColorReplacement;`, colorContext);
    assert.equal(colorContext.replace('#abcd', '#112233'), '#112233dd');
    assert.equal(colorContext.replace('#aabbcc12', '#112233'), '#11223312');
    assert.equal(colorContext.replace('rgba(1, 2, 3, 0.1234)', '#112233'), 'rgb(17 34 51 / 0.1234)');
    assert.equal(colorContext.replace('hsl(10 20% 30% / 25%)', '#112233'), 'rgb(17 34 51 / 25%)');
    assert.equal(colorContext.replace('rgb(1, 2, 3)', '#112233'), '#112233');
});

function colorEditorHarness(initial) {
    class Element {
        constructor(tag) {
            this.tag = tag;
            this.children = [];
            this.attributes = {};
            this.events = {};
            this.style = {};
            this.classList = { toggle() {} };
        }
        appendChild(child) { child.parent = this; this.children.push(child); return child; }
        remove() {
            if (this.parent) this.parent.children.splice(this.parent.children.indexOf(this), 1);
            this.parent = null;
        }
        setAttribute(name, value) { this.attributes[name] = value; }
        addEventListener(name, callback) { this.events[name] = callback; }
        click() { this.events.click?.({ target: this }); }
        focus() {}
        contains(target) { return this === target || this.children.some(child => child.contains(target)); }
        querySelectorAll(selector) {
            const result = [];
            const visit = element => {
                for (const child of element.children) {
                    if (selector === child.tag || selector === `.${child.className}`) result.push(child);
                    visit(child);
                }
            };
            visit(this);
            return result;
        }
        querySelector(selector) { return this.querySelectorAll(selector)[0] || null; }
        getBoundingClientRect() { return { left: 30, top: 40, bottom: 55, width: 200, height: 130 }; }
        getContext() {
            let fillStyle = '#000000';
            return {
                get fillStyle() { return fillStyle; },
                set fillStyle(value) { fillStyle = value.slice(0, 7); }
            };
        }
    }
    const wrapper = new Element('div');
    const input = new Element('textarea');
    let text = initial;
    let change;
    const cm = {
        getWrapperElement: () => wrapper,
        getInputField: () => input,
        getValue: () => text,
        operation: callback => callback(),
        posFromIndex: index => index,
        indexFromPos: index => index,
        getTokenTypeAt: () => 'string',
        setBookmark(index, { widget }) {
            wrapper.appendChild(widget);
            return { find: () => index, clear: () => widget.remove() };
        },
        getRange: (start, end) => text.slice(start, end),
        replaceRange(value, start, end) {
            text = text.slice(0, start) + value + text.slice(end);
            change();
        },
        on(name, callback) { if (name === 'change') change = callback; },
        setOption() {},
        focus() {},
        refresh() {},
        toTextArea() {}
    };
    const document = {
        body: new Element('body'),
        createElement: tag => new Element(tag),
        addEventListener() {},
        removeEventListener() {}
    };
    const errors = [];
    let nextTimer = 0;
    const timers = new Map();
    const state = {
        CodeMirror: { fromTextArea: () => cm }, document,
        CSS: { supports: () => true },
        window: { innerWidth: 800, innerHeight: 600, addEventListener() {}, removeEventListener() {} },
        ResizeObserver: class { observe() {} disconnect() {} },
        requestAnimationFrame: callback => callback(),
        setTimeout(callback) { const id = ++nextTimer; timers.set(id, callback); return id; },
        clearTimeout(id) { timers.delete(id); }
    };
    const context = { ...state, errors };
    vm.runInNewContext(`${colorSource}\nthis.editor = initAutomationEditor({}, () => {}, error => errors.push(error));`, context);
    function flush() {
        const callbacks = Array.from(timers.values());
        timers.clear();
        callbacks.forEach(callback => callback());
    }
    flush();
    return {
        editor: context.editor, wrapper, document, errors, getValue: () => text, flush,
        setValue(value) { text = value; change(); }
    };
}

test('palette selection and custom picker update only the chosen color and keep alpha', () => {
    const h = colorEditorHarness("'#11223380'");
    h.wrapper.querySelector('.automation-color-swatch').click();
    let panel = h.document.body.querySelector('.automation-color-palette');
    const buttons = panel.querySelectorAll('.automation-color-preset');
    assert.equal(buttons.length, 18);
    buttons.find(button => button.attributes['aria-label'] === 'Choose color #34c759').click();
    assert.equal(h.getValue(), "'#34c75980'");
    assert.equal(h.document.body.querySelector('.automation-color-palette'), null);
    h.flush();
    h.wrapper.querySelector('.automation-color-swatch').click();
    panel = h.document.body.querySelector('.automation-color-palette');
    const custom = panel.querySelector('.automation-color-custom-row').querySelector('input');
    custom.value = '#abcdef';
    custom.events.input();
    panel.querySelector('.automation-color-custom-row').querySelector('button').click();
    assert.equal(h.getValue(), "'#abcdef80'");
    assert.deepEqual(h.errors, []);
    h.editor.dispose();
});

test('custom color rejects invalid hex and RGB sliders update the selection', () => {
    const h = colorEditorHarness("'#11223380'");
    h.wrapper.querySelector('.automation-color-swatch').click();
    const panel = h.document.body.querySelector('.automation-color-palette');
    const row = panel.querySelector('.automation-color-custom-row');
    const hex = row.querySelector('input');
    hex.value = '#xyz';
    row.querySelector('button').click();
    assert.equal(h.getValue(), "'#11223380'");
    assert.match(panel.querySelector('.automation-color-error').textContent, /RRGGBB/);
    const red = panel.querySelectorAll('.automation-color-channel')[0].querySelector('input');
    red.value = '255';
    red.events.input();
    assert.equal(hex.value, '#ff2233');
    row.querySelector('button').click();
    assert.equal(h.getValue(), "'#ff223380'");
    h.editor.dispose();
});

test('disabling the editor closes its palette without changing the script', () => {
    const h = colorEditorHarness("'#112233'");
    h.wrapper.querySelector('.automation-color-swatch').click();
    assert.ok(h.document.body.querySelector('.automation-color-palette'));
    h.editor.setDisabled(true);
    assert.equal(h.document.body.querySelector('.automation-color-palette'), null);
    assert.equal(h.wrapper.querySelector('.automation-color-swatch').disabled, true);
    assert.equal(h.getValue(), "'#112233'");
    h.editor.dispose();
});

test('a stale open palette cannot replace text edited in the meantime', () => {
    const h = colorEditorHarness("'#112233'");
    h.wrapper.querySelector('.automation-color-swatch').click();
    h.setValue("'#abcdef'");
    h.document.body.querySelector('.automation-color-preset').click();
    assert.equal(h.getValue(), "'#abcdef'");
    assert.match(h.errors[0], /Color changed/);
    assert.equal(h.document.body.querySelector('.automation-color-palette'), null);
    h.editor.dispose();
});

test('offline dashboard fonts and their licenses are packaged with the firmware', () => {
    const htmlDir = path.join(__dirname, '../html');
    const css = fs.readFileSync(path.join(htmlDir, 'style.css'), 'utf8');
    const cmake = fs.readFileSync(path.join(__dirname, '../CMakeLists.txt'), 'utf8');
    const faces = Array.from(css.matchAll(/@font-face\s*\{([^}]+)\}/g), match => {
        const family = match[1].match(/font-family:\s*"([^"]+)"/);
        const file = match[1].match(/url\("([^"]+\.woff2)"\)/);
        assert.ok(family && file, 'Each bundled face needs a family and WOFF2 source');
        return [family[1], file[1]];
    });
    for (const name of ['DSEG14 Classic', 'DSEG7 Classic', 'Roboto Mono']) {
        assert.ok(faces.some(([family]) => family === name), `${name} is missing from CSS`);
    }
    for (const [, file] of faces) {
        assert.equal(fs.readFileSync(path.join(htmlDir, file)).subarray(0, 4).toString('ascii'), 'wOF2');
        assert.ok(cmake.includes(`/html/${file}`), `${file} is missing from firmware packaging`);
    }
    for (const file of ['dseg-license.txt', 'roboto-mono-license.txt']) {
        assert.match(fs.readFileSync(path.join(htmlDir, file), 'utf8'), /SIL OPEN FONT LICENSE Version 1\.1/i);
        assert.ok(cmake.includes(`/html/${file}`), `${file} is missing from firmware packaging`);
    }
});

function createExecution(selected, fetch) {
    const start = source.indexOf('    function integer(');
    const end = source.indexOf('    function startRun(', start);
    assert.ok(start >= 0 && end > start);
    const state = {
        AUTOMATION_PORTS: ['uart', 'i2c', 'spi', 'gpio', 'power'], DEVICE_HEADERS: { 'X-PicoLab': '1' },
        ADC_CHANNELS: 4, captureActive: false, performance, marked: [], logs: [],
        markOutput: async (pins, adj) => { state.marked.push([pins, adj]); },
        log: text => state.logs.push(text),
        timers: { set: (callback, ms) => setTimeout(callback, ms), clear: clearTimeout },
        reservations: new Set(selected), fetch, AbortController, URLSearchParams, TextEncoder,
        setTimeout, clearTimeout, HAS_ADJ_RAIL: true, WATCHDOG_TIMEOUT_MS: 1500,
        lastMainTelemetryTime: Date.now(), LiveTelemetry: {
            D: { D1: 1 }, A: { A1: 1.5 }, PSU: { i5: 1, i3: 2, ip: 3, vp: 3300 }
        },
        changes: [], powerSettings: {},
        markGpioAutomationChange(pin) { state.changes.push(pin); },
        updateKnownPowerSetting(key, value) { state.powerSettings[key] = value; }
    };
    vm.runInNewContext(`${source.slice(start, end)}\nthis.execute = execute;
        this.frame = onTelemetryFrame; this.receive = text => onUartReceive({ detail: text });`, state);
    return state;
}

test('GPIO requires reservation, validates commands and reports device rejection', async () => {
    const calls = [];
    const state = createExecution(['gpio'], async url => {
        calls.push(url);
        return { ok: true, json: async () => url.includes('pin=6')
            ? { error: 'D7 is in use by the debug probe' } : { status: 'ok' } };
    });
    const signal = new AbortController().signal;
    await assert.rejects(state.execute('gpio.write', ['D9', 1], signal), /D1 to D8/);
    await assert.rejects(state.execute('gpio.pwm', ['D1', 1000, 101], signal), /PWM duty/);
    await assert.rejects(state.execute('power.setEnabled', [true], signal), /not reserved/);
    assert.equal(calls.length, 0);
    await state.execute('gpio.pwm', ['D1', 1000, 50], signal);
    assert.equal(calls[0], '/config?pin=0&mode=pwm&pwm_freq=1000&pwm_duty=50');
    await assert.rejects(state.execute('gpio.write', ['D7', 1], signal), /debug probe/);
    assert.deepEqual(state.changes, ['D1', 'D7']);
    assert.deepEqual(JSON.parse(JSON.stringify(state.marked)), [[1, false], [64, false]]);
    // The first frames after a change can still show the old level
    let level;
    const reading = state.execute('gpio.read', ['D1'], signal).then(value => { level = value; });
    state.frame();
    await new Promise(resolve => setTimeout(resolve, 40));
    assert.equal(level, undefined);
    state.LiveTelemetry.D.D1 = 0;
    state.frame();
    await reading;
    assert.equal(level, 0);
    await state.execute('gpio.mode', ['D2', 'in'], signal);
    assert.equal(state.marked.length, 2);
    state.lastMainTelemetryTime = 0;
    await assert.rejects(state.execute('gpio.read', ['D1'], signal), /stale/);
});

test('power controls validate values, track uncertain failures and reject stale telemetry', async () => {
    let fail = false;
    const calls = [];
    const state = createExecution(['power'], async url => {
        calls.push(url);
        if (fail) throw new Error('disconnected');
        return { ok: true, json: async () => ({ status: 'ok' }) };
    });

    const signal = new AbortController().signal;
    await assert.rejects(state.execute('power.setVoltage', [5.1], signal), /Voltage/);
    await assert.rejects(state.execute('power.setCurrentLimit', [125], signal), /multiple of 50/);
    assert.equal(calls.length, 0);
    await state.execute('power.setVoltage', [3.3], signal);
    assert.equal(calls[0], '/power?output=adj&voltage=3.3');
    assert.equal(state.powerSettings.setVoltage, 3.3);
    const frames = setInterval(state.frame, 5);
    const sample = await state.execute('power.read', [], signal);
    clearInterval(frames);
    assert.equal(sample.voltageAdj, 3.3);
    assert.equal(sample.currentAdj, 3);
    fail = true;
    await assert.rejects(state.execute('power.setEnabled', [true], signal), /disconnected/);
    assert.equal(state.powerSettings.enabled, null);
    state.lastMainTelemetryTime = 0;
    await assert.rejects(state.execute('power.read', [], signal), /stale/);
    await assert.rejects(state.execute('power.setEnabled', [false], signal), /stale/);
    assert.equal(calls.length, 2);
    state.HAS_ADJ_RAIL = false;
    await assert.rejects(state.execute('power.setEnabled', [false], signal), /unavailable/);
});

test('UART reports an ambiguous send failure and requires device acknowledgement', async () => {
    let response = { ok: true, json: async () => ({ status: 'ok' }) };
    const state = createExecution(['uart'], async () => response);
    const signal = new AbortController().signal;
    await state.execute('uart.write', ['test'], signal);
    response = { ok: true, json: async () => ({ error: 'UART unavailable' }) };
    await assert.rejects(state.execute('uart.write', ['test'], signal), /may have been sent.*UART unavailable/);
    state.fetch = async () => { throw new Error('Failed to fetch'); };
    await assert.rejects(state.execute('uart.write', ['test'], signal), /may have been sent.*Failed to fetch/);
});

test('analog.read checks the channel and refuses frozen or stale readings', async () => {
    const state = createExecution([], async () => { throw new Error('no request expected'); });
    const signal = new AbortController().signal;
    assert.equal(await state.execute('analog.read', ['A1'], signal), 1.5);
    await assert.rejects(state.execute('analog.read', ['A5'], signal), /A1 to A4/);
    state.ADC_CHANNELS = 3;
    await assert.rejects(state.execute('analog.read', ['A4'], signal), /unavailable on this board/);
    state.captureActive = true;
    await assert.rejects(state.execute('analog.read', ['A1'], signal), /capturing/);
    state.captureActive = false;
    state.lastMainTelemetryTime = 0;
    await assert.rejects(state.execute('analog.read', ['A1'], signal), /stale/);
});

test('UART reads return buffered text in order, time out and stop', async () => {
    const state = createExecution(['uart'], async () => {
        state.receive('OK\n');
        return { ok: true, json: async () => ({ status: 'ok' }) };
    });
    const controller = new AbortController();
    const run = (method, ...args) => state.execute(method, args, controller.signal);
    state.receive('one\ntwo\nthr');
    assert.equal(await run('uart.readUntil', '\n', 50), 'one\n');
    assert.equal(await run('uart.readUntil', '\n', 50), 'two\n');
    await assert.rejects(run('uart.readUntil', '\n', 20), /timeout/);
    const line = run('uart.readUntil', '\n', 1000);
    await assert.rejects(run('uart.read', 20), /still waiting/);
    state.receive('ee\nrest');
    assert.equal(await line, 'three\n');
    assert.equal(await run('uart.read', 20), 'rest');
    assert.equal(await run('uart.read', 20), '');
    state.receive('old OK');
    assert.equal(await run('uart.exchange', 'AT', 'OK', 200), 'OK\n');
    state.receive('x');
    await run('uart.clear');
    assert.equal(await run('uart.read', 5), '');
    state.receive('a'.repeat(70000));
    assert.equal((await run('uart.read', 5)).length, 65536);
    assert.equal(state.logs.length, 1);
    await assert.rejects(run('uart.read', 0), /Timeout/);
    const waiting = run('uart.read', 5000);
    controller.abort();
    await assert.rejects(waiting, /Stopped/);
});

test('interfaces are found in code but not in comments or quoted text', () => {
    const ports = script => Array.from(context.editor.ports(script));
    assert.deepEqual(ports("await i2c.scan(); log('uart.write'); // spi.read()\n/* gpio.read() */"), ['i2c']);
    assert.deepEqual(ports("log('http://x'); await gpio . write('D1', 1); log(`${await power.read()}`)"), ['gpio', 'power']);
    assert.deepEqual(ports("sample.power.value; const uart = 1; myspi.read(); log(\"it's\"); await uart.read(5)"), ['uart']);
    assert.deepEqual(ports(context.editor.examples.dashboardDemo), []);
});

test('recorded data exports as CSV with quoting and no spreadsheet formulas', () => {
    const rows = [
        { time: 0, values: new Map([['volts', 1.5], ['note', 'a,"b"']]) },
        { time: 1000, values: new Map([['volts', -2], ['text', '=1+1'], ['level', '-3']]) }
    ];
    assert.equal(context.editor.csv(rows, ';'),
        'Time;volts;note;text;level\n1970-01-01T00:00:00.000Z;1.5;"a,""b""";;\n' +
        "1970-01-01T00:00:01.000Z;-2;;'=1+1;-3\n");
});

test('named scripts keep the script saved by older versions and changes from other tabs', () => {
    const data = new Map([['picolab-automation-script', 'old']]);
    const storage = { getItem: key => data.has(key) ? data.get(key) : null, setItem: (key, value) => data.set(key, value) };
    const plain = value => JSON.parse(JSON.stringify(value));
    const a = context.editor.scripts(storage), b = context.editor.scripts(storage);
    assert.deepEqual(plain(a.load()), { current: 'My script', scripts: [{ name: 'My script', source: 'old' }] });
    a.save('__proto__', 'one');
    b.save('Blink', 'two');
    assert.deepEqual(plain(a.load().scripts.map(item => item.name).sort()), ['Blink', 'My script', '__proto__']);
    a.save('Blink', 'three');
    a.remove('My script');
    assert.deepEqual(plain(b.load().scripts.find(item => item.name === 'Blink')), { name: 'Blink', source: 'three' });
    assert.equal(b.load().scripts.length, 2);
    assert.equal(data.get('picolab-automation-script'), 'old');
    data.set('picolab-automation-scripts', '{}');
    assert.throws(() => a.save('x', 'y'), /damaged/);
});

function runWorker(script, recordLimit = 100) {
    const messages = [];
    const worker = { performance, setTimeout, clearTimeout, postMessage: message => messages.push(message) };
    vm.runInNewContext(`${source}\nautomationWorkerMain();`, worker);
    return worker.onmessage({ data: { type: 'run', source: context.editor.body(script), recordLimit } }).then(() => messages);
}

test('worker provides every documented name and lets scripts reuse them', async () => {
    const names = Array.from(context.editor.globals);
    const messages = await runWorker(`log([${names.map(name => `typeof ${name}`)}].includes('undefined'))`);
    assert.equal(messages[0].text, 'false');
    assert.equal(context.editor.check('const record = 1; let analog = record; // end'), null);
    assert.equal((await runWorker('const record = 1; log(record); // end')).at(-1).type, 'done');
});

test('worker limits log lines and recorded rows', async () => {
    const messages = await runWorker(`for (let i = 0; i < 5000; i++) { log(i); } for (let i = 0; i < 150; i++) record({ i, on: true, text: null });`);
    assert.equal(messages.at(-1).type, 'done');
    const logs = messages.filter(message => message.type === 'log');
    assert.ok(logs.length <= 1002, String(logs.length));
    assert.match(logs.at(-1).text, /log lines skipped/);
    const rows = messages.filter(message => message.type === 'record');
    assert.equal(rows.length, 100);
    assert.deepEqual(JSON.parse(JSON.stringify(rows[1].row)), [['i', 1], ['on', true], ['text', '']]);
    assert.match((await runWorker('record(5)')).at(-1).error, /needs an object/);
});

test('every keeps its pace, skips missed times, waits for the callback and stops', async () => {
    const start = performance.now();
    const messages = await runWorker(`let n = 0; await every(40, async () => { log(performance.now()); await sleep(n === 1 ? 60 : 15); return ++n < 4; });`);
    const times = messages.filter(message => message.type === 'log').map(message => Number(message.text) - start);
    assert.equal(times.length, 4);
    const steps = [40, 120, 160]; // The second call lasts past the third time, so that one is skipped
    steps.forEach((step, i) => assert.ok(Math.abs(times[i + 1] - times[0] - step) < 20, times.join()));
    assert.match((await runWorker('await every(0, () => {})')).at(-1).error, /at least 1 ms/);
});
