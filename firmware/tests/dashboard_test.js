const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const dashboardSource = fs.readFileSync(path.join(__dirname, '../html/dashboard.js'), 'utf8');
const automationSource = fs.readFileSync(path.join(__dirname, '../html/automation.js'), 'utf8');

class Element {
    constructor() {
        this.children = [];
        this.attributes = {};
        this.style = { setProperty(name, value) { this[name] = value; } };
        this.events = {};
        const classes = new Set();
        this.classList = {
            toggle: (name, force) => {
                const enabled = force === undefined ? !classes.has(name) : force;
                if (enabled) classes.add(name); else classes.delete(name);
                this.attributes.class = [...classes].join(' ');
                return enabled;
            },
            contains: name => classes.has(name)
        };
        this._text = '';
    }
    set className(value) { this.attributes.class = value; }
    set textContent(value) { this.children = []; this._text = value; }
    get textContent() { return this._text; }
    set innerHTML(html) { this.children = []; this.addHtml(html); }
    addHtml(html) {
        for (const match of html.matchAll(/<([a-z]+)([^>]*)>/gi)) {
            const element = new Element();
            for (const attribute of match[2].matchAll(/([\w-]+)="([^"]*)"/g)) {
                element.attributes[attribute[1]] = attribute[2];
            }
            this.children.push(element);
        }
    }
    insertAdjacentHTML(_position, html) { this.addHtml(html); }
    appendChild(child) { this.children.push(child); return child; }
    insertBefore(child, reference) {
        const index = this.children.indexOf(reference);
        this.children.splice(index < 0 ? this.children.length : index, 0, child);
    }
    addEventListener(name, callback) { this.events[name] = callback; }
    click() { this.events.click({ stopPropagation() {} }); }
    attachShadow() { this.shadowRoot = new Element(); return this.shadowRoot; }
    setAttribute(name, value) { this.attributes[name] = value; }
    getAttribute(name) { return this.attributes[name] ?? null; }
    querySelectorAll(selector) {
        const found = [];
        const visit = node => {
            for (const child of node.children) {
                if (selector === '[data-field]' && child.getAttribute('data-field') !== null) found.push(child);
                else if (selector.startsWith('.') && (child.attributes.class || '').split(' ').includes(selector.slice(1))) found.push(child);
                visit(child);
            }
        };
        visit(this);
        return found;
    }
    querySelector(selector) { return this.querySelectorAll(selector)[0] || null; }
}

function harness() {
    const listeners = new Map();
    const wins = [];
    class WinBox {
        constructor(options) {
            Object.assign(this, options);
            this.host = options.mount;
            this.window = new Element();
            for (const name of options.class) this.window.classList.toggle(name, true);
            const controls = new Element();
            controls.className = 'wb-control';
            const close = new Element();
            close.className = 'wb-close';
            controls.appendChild(close);
            this.window.appendChild(controls);
            wins.push(this);
        }
        close() { this.onclose(); this.closed = true; }
        setTitle(title) { this.title = title; }
        resize(width, height) { this.width = width; this.height = height; }
        move(x, y) { this.x = x; this.y = y; }
        focus() { if (this.onfocus) this.onfocus(); }
    }
    const window = {
        innerWidth: 1200, innerHeight: 800,
        addEventListener(name, callback) { listeners.set(name, callback); },
        removeEventListener(name) { listeners.delete(name); }
    };
    const context = { window, WinBox, document: { createElement: () => new Element() } };
    vm.runInNewContext(`${dashboardSource}\nthis.manager = createDashboardManager();`, context);
    return { manager: context.manager, wins, window, listeners };
}

test('gauge validates data and clips its bar without hiding the value', () => {
    const h = harness();
    h.manager.create({ id: 'level', type: 'gauge', min: 0, max: 5, decimals: 1 });
    const root = h.wins[0].host.shadowRoot;
    h.manager.update('level', 7);
    assert.equal(root.querySelector('.value').textContent, '7.0');
    assert.equal(root.querySelector('.meter-fill').style.width, '100%');
    assert.throws(() => h.manager.update('level', NaN), /finite number/);
    assert.equal(root.querySelector('.value').textContent, '7.0');
    assert.throws(() => h.manager.create({ id: 'bad', min: 5, max: 5 }), /min < max/);
    h.manager.dispose();
});

test('repeated creation preserves chart history and changed options reset it', () => {
    const h = harness();
    const options = { id: 'chart', title: 'History', type: 'chart' };
    h.manager.create(options);
    h.wins[0].move(400, 200);
    for (let i = 0; i < 125; i++) h.manager.update('chart', i);
    const points = () => h.wins[0].host.shadowRoot.querySelector('.plot-line').getAttribute('points');
    assert.equal(points().split(' ').length, 120);
    h.manager.create(options);
    assert.equal(h.wins.length, 1);
    assert.equal(h.wins[0].x, 400);
    assert.equal(points().split(' ').length, 120);
    h.manager.create({ ...options, title: 'New history' });
    assert.equal(h.wins[0].title, 'New history');
    assert.equal(points(), null);
    h.manager.update('chart', 10);
    assert.equal(points().split(' ').length, 2);
    h.manager.dispose();
});

test('custom fields receive text atomically and invalid or closed panels fail', () => {
    const h = harness();
    h.manager.create({
        id: 'custom', type: 'custom',
        html: '<b data-field="reading"></b><span data-field="reading"></span><i data-field="unit"></i>'
    });
    const root = h.wins[0].host.shadowRoot;
    const fields = root.querySelectorAll('[data-field]');
    h.manager.update('custom', { reading: '<img onerror=alert(1)>', unit: 'V' });
    assert.equal(fields[0].textContent, '<img onerror=alert(1)>');
    assert.equal(fields[1].textContent, '<img onerror=alert(1)>');
    assert.throws(() => h.manager.update('custom', { reading: 'changed', missing: 1 }), /not found/);
    assert.equal(fields[0].textContent, '<img onerror=alert(1)>');
    h.manager.close('custom');
    assert.throws(() => h.manager.update('custom', { reading: 2 }), /not open/);
    h.manager.create({ id: 'custom', type: 'value' });
    assert.equal(h.wins.length, 2);
    h.manager.dispose();
    assert.equal(h.listeners.size, 0);
    assert.equal(h.wins[1].closed, true);
});

test('panels are placed separately, limited, and kept reachable after resize', () => {
    const h = harness();
    h.manager.create({ id: 'one' });
    h.manager.create({ id: 'two' });
    assert.ok(h.wins[1].x >= h.wins[0].x + h.wins[0].width);
    for (let i = 0; i < 10; i++) h.manager.create({ id: `p${i}` });
    assert.throws(() => h.manager.create({ id: 'extra' }), /At most 12/);
    h.window.innerWidth = 320;
    h.window.innerHeight = 350;
    h.listeners.get('resize')();
    for (const win of h.wins) {
        assert.ok(win.x >= 0 && win.x + win.width + 2 <= 320);
        assert.ok(win.y >= 30 && win.y + win.height + 2 <= 350);
    }
    h.manager.dispose();
});

test('pin toggles stay page-local, preserve user choice on reuse, and order multiple panels', () => {
    const h = harness();
    const options = { id: 'one', pinned: true };
    h.manager.create(options);
    h.manager.create({ id: 'two', pinned: true });
    const [one, two] = h.wins;
    const button = one.window.querySelector('.dashboard-pin');
    assert.equal(button.getAttribute('aria-pressed'), 'true');
    assert.ok(one.window.classList.contains('dashboard-pinned'));
    assert.ok(Number(two.window.style['--dashboard-stack']) > Number(one.window.style['--dashboard-stack']));
    one.focus();
    assert.ok(Number(one.window.style['--dashboard-stack']) > Number(two.window.style['--dashboard-stack']));
    button.click();
    assert.equal(button.getAttribute('aria-pressed'), 'false');
    assert.equal(one.window.classList.contains('dashboard-pinned'), false);
    h.manager.create(options);
    assert.equal(button.getAttribute('aria-pressed'), 'false');
    h.manager.create({ id: 'one', pinned: false });
    h.manager.create({ id: 'one', pinned: true });
    assert.equal(button.getAttribute('aria-pressed'), 'true');
    assert.throws(() => h.manager.create({ id: 'bad', pinned: 'yes' }), /booleans/);
    h.manager.dispose();
});

test('fixed size disables manual resize and restores dimensions after viewport shrink', () => {
    const h = harness();
    h.manager.create({ id: 'fixed', width: 400, height: 240, resizable: false });
    const win = h.wins[0];
    assert.ok(win.window.classList.contains('no-resize'));
    h.window.innerWidth = 320;
    h.window.innerHeight = 200;
    h.listeners.get('resize')();
    assert.equal(win.width, 318);
    assert.equal(win.height, 168);
    h.window.innerWidth = 1200;
    h.window.innerHeight = 800;
    h.listeners.get('resize')();
    assert.equal(win.width, 400);
    assert.equal(win.height, 240);
    h.manager.create({ id: 'fixed', width: 400, height: 240, resizable: true });
    assert.equal(win.window.classList.contains('no-resize'), false);
    win.resize(500, 300);
    h.manager.create({ id: 'fixed', width: 400, height: 240, resizable: false });
    assert.equal(win.width, 400);
    assert.equal(win.height, 240);
    assert.ok(win.window.classList.contains('no-resize'));
    assert.throws(() => h.manager.create({ id: 'bad', resizable: 0 }), /booleans/);
    h.manager.dispose();
});

test('worker dashboard handles send awaited calls and propagate errors', async () => {
    const messages = [];
    const worker = { performance, setTimeout, clearTimeout, queueMicrotask };
    worker.postMessage = message => {
        messages.push(message);
        if (message.type === 'call') {
            queueMicrotask(() => worker.onmessage({ data: {
                type: 'result', id: message.id,
                ...(message.method === 'dashboard.close' ? { error: 'already closed' } : { value: 'sample' })
            } }));
        }
    };
    vm.runInNewContext(`${automationSource}\nautomationWorkerMain();`, worker);
    await worker.onmessage({ data: { type: 'run', source: `
        const panel = await dashboard.create({ id: 'sample' });
        await panel.update(42);
        try { await panel.close(); } catch (error) { log(error.message); }
    ` } });
    assert.deepEqual(messages.filter(message => message.type === 'call').map(message => message.method),
        ['dashboard.create', 'dashboard.update', 'dashboard.close']);
    assert.equal(messages.find(message => message.type === 'log').text, 'already closed');
    assert.equal(messages.at(-1).type, 'done');
});

test('worker reports unfinished dashboard calls instead of completing successfully', async () => {
    const messages = [];
    const worker = { performance, setTimeout, clearTimeout, postMessage: message => messages.push(message) };
    vm.runInNewContext(`${automationSource}\nautomationWorkerMain();`, worker);
    await worker.onmessage({ data: { type: 'run', source: "dashboard.create({ id: 'unfinished' });" } });
    assert.equal(messages[0].method, 'dashboard.create');
    assert.equal(messages.at(-1).type, 'error');
    assert.match(messages.at(-1).error, /pending API calls; use await/);
});

test('caught dashboard serialization errors do not leave a pending call', async () => {
    const messages = [];
    const worker = { performance, setTimeout, clearTimeout, postMessage(message) {
        if (message.type === 'call') throw new Error('Cannot clone');
        messages.push(message);
    } };
    vm.runInNewContext(`${automationSource}\nautomationWorkerMain();`, worker);
    await worker.onmessage({ data: { type: 'run', source: `
        try { await dashboard.create({ id: 'invalid', action: () => {} }); }
        catch (error) { log(error.message); }
    ` } });
    assert.equal(messages[0].text, 'Cannot clone');
    assert.equal(messages.at(-1).type, 'done');
});
