const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

function createHarness(initial, send = async () => {}) {
    let activeElement = null;
    let panel;
    const elements = {};
    class Element extends EventTarget {
        constructor(tag = 'div') {
            super();
            this.tagName = tag;
            this.children = [];
            this.attributes = {};
            this.value = '';
            this.disabled = false;
            this.type = tag === 'input' ? 'text' : '';
            this._text = '';
        }
        set textContent(value) { this._text = String(value); this.children = []; }
        get textContent() { return this._text; }
        set innerHTML(value) {
            this._html = value;
            if (this.className === 'app-content slot-window-content') {
                panel = this;
                for (const selector of ['.slot-list', '.slot-editor', '.slot-status', '.slot-panel-title', '.slot-port-status']) {
                    elements[selector] = new Element();
                    this.appendChild(elements[selector]);
                }
            }
        }
        appendChild(child) { this.children.push(child); return child; }
        append(...children) { children.forEach(child => this.appendChild(child)); }
        setAttribute(name, value) { this.attributes[name] = String(value); }
        getAttribute(name) { return this.attributes[name] ?? null; }
        click() { if (!this.disabled) this.dispatchEvent(new Event('click')); }
        focus() { activeElement = this; }
        scrollIntoView() {}
        setSelectionRange() {}
        contains(target) { return this === target || this.children.some(child => child.contains?.(target)); }
        querySelector(selector) { return this === panel ? elements[selector] || null : null; }
        querySelectorAll(selector) {
            const result = [];
            function visit(node) {
                if (selector === '[aria-label]' && node.getAttribute?.('aria-label')) result.push(node);
                node.children?.forEach(visit);
            }
            visit(this);
            return result;
        }
    }

    const host = new Element();
    const quick = {
        '.slot-open': new Element('button'),
        '.slot-quick-status': new Element(),
        '.slot-quick-stop': new Element('button')
    };
    Object.values(quick).forEach(element => host.appendChild(element));
    host.querySelector = selector => quick[selector] || null;
    const portStatus = new Element();
    const log = { getBoundingClientRect: () => ({ bottom: 430 }) };
    const container = new Element();
    container.querySelector = selector => ({
        '.command-slots': host, '.port-status': portStatus, '.terminal-display': log
    })[selector] || null;
    container.appendChild(host);
    const document = {
        createElement: tag => new Element(tag),
        createTextNode: text => { const node = new Element(); node.textContent = text; return node; },
        get activeElement() { return activeElement; }
    };
    const data = new Map();
    if (initial) data.set('picolab-command-slots-uart', JSON.stringify(initial));
    const localStorage = {
        getItem: key => data.get(key) ?? null,
        setItem: (key, value) => data.set(key, value)
    };
    const window = new EventTarget();
    window.innerWidth = 1280;
    window.innerHeight = 800;
    const windows = [];
    class WinBox {
        constructor(options) {
            Object.assign(this, options);
            windows.push(this);
        }
        show() {}
        restore() {}
        focus() {}
        move(x, y) { this.x = x; this.y = y; }
        resize(width, height) { this.width = width; this.height = height; }
        close(force) {
            if (this.onclose(force)) return true;
            this.closed = true;
            return false;
        }
    }
    const context = {
        window, document, localStorage, Event, setTimeout, clearTimeout, WinBox,
        confirm: () => true
    };
    const locksSource = fs.readFileSync(path.join(__dirname, '../html/port-locks.js'), 'utf8');
    const slotsSource = fs.readFileSync(path.join(__dirname, '../html/command-slots.js'), 'utf8');
    vm.runInNewContext(`${locksSource}\n${slotsSource}\nthis.init = initCommandSlots; this.locks = portLocks;`, context);
    let loaded = null;
    const options = {
        getCurrent: () => ({ text: 'NEW', baud: '9600' }),
        getParentWindow: () => ({ x: 200, y: 100, width: 540, height: 400, show() {}, restore() {}, focus() {} }),
        loadCommand: command => { loaded = command; },
        isValid: command => !!command && typeof command.text === 'string',
        send, summarize: command => `${command.text} (${command.baud})`,
        preview: command => command.text
    };
    const controls = context.init(container, 'uart', options);
    quick['.slot-open'].click();
    const find = label => panel.querySelectorAll('[aria-label]').find(element => element.getAttribute('aria-label') === label);
    return { controls, context, elements, quick, windows, find, data, get loaded() { return loaded; } };
}

const flush = () => new Promise(resolve => setImmediate(resolve));

test('legacy slots remain sendable and save individual names and intervals', async () => {
    const sent = [];
    const legacy = [{ text: 'AT', baud: '9600' }, ...Array(7).fill(null)];
    const h = createHarness(legacy, async command => { sent.push(command.text); });
    h.find('Send slot 1: AT').click();
    await flush();
    assert.deepEqual(sent, ['AT']);
    h.find('Edit slot 1').click();
    const name = h.find('Name for slot 1');
    const interval = h.find('Repeat interval for slot 1 in seconds');
    name.value = 'Reset';
    name.dispatchEvent(new Event('input'));
    interval.value = '0.05';
    interval.dispatchEvent(new Event('input'));
    h.find('Save settings for slot 1').click();
    assert.match(h.elements['.slot-status'].textContent, /Interval must be/);
    assert.equal(JSON.parse(h.data.get('picolab-command-slots-uart'))[0].slotName, undefined);
    interval.value = '0.25';
    interval.dispatchEvent(new Event('input'));
    h.find('Save settings for slot 1').click();
    const saved = JSON.parse(h.data.get('picolab-command-slots-uart'))[0];
    assert.equal(saved.slotName, 'Reset');
    assert.equal(saved.slotInterval, 0.25);
    h.find('Edit slot 1').click();
    h.find('Load slot 1 into editor').click();
    assert.equal(h.loaded.text, 'AT');
    h.controls.dispose();
    const reopened = createHarness(JSON.parse(h.data.get('picolab-command-slots-uart')));
    assert.ok(reopened.find('Send slot 1: Reset'));
    reopened.find('Edit slot 1').click();
    assert.equal(reopened.find('Repeat interval for slot 1 in seconds').value, '0.25');
    reopened.controls.dispose();
});

test('repeating holds the lock until the in-flight command ends', async () => {
    let finish;
    const h = createHarness([{ text: 'AT', baud: '9600', slotInterval: 0.1 }, ...Array(7).fill(null)],
        () => new Promise(resolve => { finish = resolve; }));
    h.find('Repeat slot 1').click();
    assert.ok(h.context.locks.owner('uart'));
    h.find('Edit slot 1').click();
    assert.equal(h.find('Clear slot 1').disabled, true);
    assert.equal(h.find('Replace command in slot 1').disabled, true);
    h.find('Stop repeating slot 1').click();
    assert.ok(h.context.locks.owner('uart'));
    assert.match(h.elements['.slot-status'].textContent, /waiting/);
    finish();
    await flush();
    assert.equal(h.context.locks.owner('uart'), undefined);
    assert.equal(h.find('Clear slot 1').disabled, false);
    h.controls.dispose();
});

test('repeat uses the saved interval and stops on a send failure', async () => {
    const calls = [];
    let secondCall;
    const finished = new Promise((resolve, reject) => {
        const timer = setTimeout(() => reject(new Error('Second repeat did not run')), 1500);
        secondCall = () => { clearTimeout(timer); resolve(); };
    });
    const h = createHarness([{ text: 'AT', baud: '9600', slotInterval: 0.1 }, ...Array(7).fill(null)], async () => {
        calls.push(Date.now());
        if (calls.length === 2) {
            secondCall();
            throw new Error('device error');
        }
    });
    h.find('Repeat slot 1').click();
    await finished;
    await flush();
    assert.equal(calls.length, 2);
    assert.ok(calls[1] - calls[0] >= 90);
    assert.match(h.elements['.slot-status'].textContent, /device error/);
    assert.equal(h.context.locks.owner('uart'), undefined);
    h.controls.dispose();
});

test('automation reservations disable sends without losing edited settings', () => {
    const h = createHarness([{ text: 'AT', baud: '9600' }, ...Array(7).fill(null)]);
    h.find('Edit slot 1').click();
    const name = h.find('Name for slot 1');
    name.value = 'Draft';
    name.dispatchEvent(new Event('input'));
    const owner = { kind: 'automation', label: 'Automation' };
    h.context.locks.acquire(['uart'], owner);
    assert.equal(h.find('Send slot 1: AT').disabled, true);
    assert.equal(h.find('Repeat slot 1').disabled, true);
    assert.equal(h.find('Name for slot 1').value, 'Draft');
    h.context.locks.release(owner);
    assert.equal(h.find('Send slot 1: AT').disabled, false);
    assert.equal(h.find('Name for slot 1').value, 'Draft');
    h.context.confirm = () => false;
    assert.equal(h.controls.beforeClose(), false);
    h.context.confirm = () => true;
    assert.equal(h.controls.beforeClose(), true);
    h.controls.dispose();
});

test('closing the slot window keeps a repeat running and the tool can stop it', async () => {
    let finish;
    const h = createHarness([{ text: 'AT', baud: '9600', slotInterval: 0.1 }, ...Array(7).fill(null)],
        () => new Promise(resolve => { finish = resolve; }));
    h.quick['.slot-open'].click();
    assert.equal(h.windows.length, 1);
    h.find('Repeat slot 1').click();
    h.windows[0].close();
    assert.ok(h.context.locks.owner('uart'));
    assert.equal(h.quick['.slot-quick-stop'].hidden, false);
    assert.match(h.quick['.slot-quick-status'].textContent, /Repeating #1/);
    h.quick['.slot-quick-stop'].click();
    assert.ok(h.context.locks.owner('uart'));
    finish();
    await flush();
    assert.equal(h.context.locks.owner('uart'), undefined);
    assert.equal(h.quick['.slot-quick-stop'].hidden, true);
    h.quick['.slot-open'].click();
    assert.equal(h.windows.length, 2);
    assert.ok(h.find('Send slot 1: AT'));
    h.controls.dispose();
});

test('scheduled repeats continue after the slot window closes', async () => {
    let calls = 0;
    let secondCall;
    const finished = new Promise((resolve, reject) => {
        const timer = setTimeout(() => reject(new Error('Repeat did not continue')), 1500);
        secondCall = () => { clearTimeout(timer); resolve(); };
    });
    const h = createHarness([{ text: 'AT', baud: '9600', slotInterval: 0.1 }, ...Array(7).fill(null)], async () => {
        if (++calls === 2) secondCall();
    });
    h.find('Repeat slot 1').click();
    h.windows[0].close();
    await finished;
    h.quick['.slot-quick-stop'].click();
    await flush();
    assert.equal(calls, 2);
    assert.equal(h.context.locks.owner('uart'), undefined);
    h.controls.dispose();
});

test('closing the slot window protects unsaved settings', () => {
    const h = createHarness([{ text: 'AT', baud: '9600' }, ...Array(7).fill(null)]);
    h.find('Edit slot 1').click();
    const name = h.find('Name for slot 1');
    name.value = 'Draft';
    name.dispatchEvent(new Event('input'));
    h.context.confirm = () => false;
    assert.equal(h.windows[0].close(), true);
    assert.equal(h.find('Name for slot 1').value, 'Draft');
    h.context.confirm = () => true;
    assert.equal(h.windows[0].close(), false);
    h.quick['.slot-open'].click();
    assert.equal(h.find('Name for slot 1'), undefined);
    h.controls.dispose();
});

test('closing the tool closes the slot window and retains a lock until the request ends', async () => {
    let finish;
    const h = createHarness([{ text: 'AT', baud: '9600' }, ...Array(7).fill(null)],
        () => new Promise(resolve => { finish = resolve; }));
    h.find('Repeat slot 1').click();
    h.controls.dispose();
    assert.equal(h.windows[0].closed, true);
    assert.ok(h.context.locks.owner('uart'));
    finish();
    await flush();
    assert.equal(h.context.locks.owner('uart'), undefined);
});

test('small screens place the window below the log when there is room', () => {
    const h = createHarness([{ text: 'AT', baud: '9600' }, ...Array(7).fill(null)]);
    h.windows[0].close();
    h.context.window.innerWidth = 900;
    h.context.window.innerHeight = 700;
    h.quick['.slot-open'].click();
    assert.equal(h.windows[1].y, 438);
    assert.ok(h.windows[1].y + h.windows[1].height <= 700);
    h.controls.dispose();
});

test('viewport shrink keeps the independent window reachable', () => {
    const h = createHarness([{ text: 'AT', baud: '9600' }, ...Array(7).fill(null)]);
    h.context.window.innerWidth = 320;
    h.context.window.innerHeight = 350;
    h.context.window.dispatchEvent(new Event('resize'));
    const popup = h.windows[0];
    assert.ok(popup.x >= 0 && popup.x + popup.width <= 320);
    assert.ok(popup.y >= 30 && popup.y + popup.height <= 350);
    h.controls.dispose();
});
