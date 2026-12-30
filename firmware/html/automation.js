function automationWorkerMain() {
    let nextId = 0;
    const pending = new Map();
    const call = (method, ...args) => new Promise((resolve, reject) => {
        const id = ++nextId;
        pending.set(id, { resolve, reject });
        try {
            postMessage({ type: 'call', id, method, args });
        } catch (error) {
            pending.delete(id);
            reject(error);
        }
    });

    onmessage = async ({ data }) => {
        if (data.type === 'result') {
            const request = pending.get(data.id);
            if (!request) return;
            pending.delete(data.id);
            if (data.error) request.reject(new Error(data.error));
            else request.resolve(data.value);
            return;
        }
        if (data.type !== 'run') return;

        const describe = value => {
            if (typeof value === 'string') return value;
            if (value instanceof Error) return String(value);
            try {
                const text = JSON.stringify(value);
                return text === undefined ? String(value) : text;
            } catch (error) {
                return String(value);
            }
        };
        // A script that logs in a tight loop would otherwise freeze the page
        const LOG_LINES_PER_SECOND = 500;
        const LOG_LINE_LENGTH = 10000;
        let logWindow = 0, logCount = 0, logSkipped = 0;
        const reportSkipped = () => {
            if (logSkipped) postMessage({ type: 'log', text: `(${logSkipped} log lines skipped; the limit is ${LOG_LINES_PER_SECOND} per second)` });
            logSkipped = 0;
        };
        const log = (...values) => {
            const now = performance.now();
            if (now - logWindow >= 1000) {
                reportSkipped();
                logWindow = now;
                logCount = 0;
            }
            if (++logCount > LOG_LINES_PER_SECOND) {
                logSkipped++;
                return;
            }
            const text = values.map(describe).join(' ');
            postMessage({ type: 'log', text: text.length > LOG_LINE_LENGTH ? `${text.slice(0, LOG_LINE_LENGTH)}...` : text });
        };
        let recordCount = 0;
        const record = values => {
            if (!values || typeof values !== 'object' || Array.isArray(values)) {
                throw new Error('record needs an object such as { voltage: 3.3 }');
            }
            if (++recordCount > data.recordLimit) {
                if (recordCount === data.recordLimit + 1) log(`Recording stopped at ${data.recordLimit} rows`);
                return;
            }
            const row = Object.entries(values).map(([key, value]) =>
                [key, typeof value === 'number' || typeof value === 'boolean' ? value : value == null ? '' : describe(value)]);
            postMessage({ type: 'record', time: Date.now(), row });
        };
        const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
        const every = async (ms, callback) => {
            if (!Number.isFinite(ms) || ms < 1) throw new Error('every needs an interval of at least 1 ms');
            if (typeof callback !== 'function') throw new Error('every needs a function to run');
            let next = performance.now();
            while (await callback() !== false) {
                next += ms;
                const late = performance.now() - next;
                if (late > 0) next += Math.ceil(late / ms) * ms;
                await sleep(Math.max(0, next - performance.now()));
            }
        };
        const uart = {
            setup: baud => call('uart.setup', baud),
            write: text => call('uart.write', text),
            exchange: (text, expected, timeoutMs = 2000) => call('uart.exchange', text, expected, timeoutMs),
            read: (timeoutMs = 1000) => call('uart.read', timeoutMs),
            readUntil: (expected, timeoutMs = 2000) => call('uart.readUntil', expected, timeoutMs),
            clear: () => call('uart.clear')
        };
        const i2c = {
            setup: baud => call('i2c.setup', baud),
            scan: () => call('i2c.scan'),
            write: (address, hex) => call('i2c.write', address, hex),
            read: (address, length) => call('i2c.read', address, length),
            writeRead: (address, hex, length) => call('i2c.writeRead', address, hex, length)
        };
        const spi = {
            setup: baud => call('spi.setup', baud),
            write: hex => call('spi.write', hex),
            read: (length, pad = 0) => call('spi.read', length, pad),
            writeRead: (hex, length, pad = 0) => call('spi.writeRead', hex, length, pad)
        };
        const gpio = {
            mode: (pin, mode) => call('gpio.mode', pin, mode),
            write: (pin, value) => call('gpio.write', pin, value),
            read: pin => call('gpio.read', pin),
            pull: (pin, pull) => call('gpio.pull', pin, pull),
            pwm: (pin, frequency, duty) => call('gpio.pwm', pin, frequency, duty),
            drive: (pin, milliamps) => call('gpio.drive', pin, milliamps)
        };
        const analog = { read: pin => call('analog.read', pin) };
        const power = {
            setEnabled: enabled => call('power.setEnabled', enabled),
            setVoltage: volts => call('power.setVoltage', volts),
            setCurrentLimit: milliamps => call('power.setCurrentLimit', milliamps),
            read: () => call('power.read')
        };
        const dashboard = {
            create: async options => {
                const id = await call('dashboard.create', options);
                return {
                    update: value => call('dashboard.update', id, value),
                    close: () => call('dashboard.close', id)
                };
            }
        };
        try {
            const AsyncFunction = Object.getPrototypeOf(async function () {}).constructor;
            const api = { uart, i2c, spi, gpio, analog, power, dashboard, sleep, every, record, log };
            await new AsyncFunction(...Object.keys(api), data.source)(...Object.values(api));
            if (pending.size) throw new Error('Script finished with pending API calls; use await');
            reportSkipped();
            postMessage({ type: 'done' });
        } catch (error) {
            reportSkipped();
            postMessage({ type: 'error', error: error instanceof Error ? String(error) : `Error: ${describe(error)}` });
        }
    };
}

// Names a script can use; must match the api object in the worker
const AUTOMATION_GLOBALS = Object.freeze([
    'uart', 'i2c', 'spi', 'gpio', 'analog', 'power', 'dashboard', 'sleep', 'every', 'record', 'log'
]);
const AUTOMATION_PORTS = Object.freeze(['uart', 'i2c', 'spi', 'gpio', 'power']);
const AUTOMATION_PIN_NAMES = Object.freeze(['D1', 'D2', 'D3', 'D4', 'D5', 'D6', 'D7', 'D8']);
const AUTOMATION_RECORD_LIMIT = 100000;

const AUTOMATION_EXAMPLES = Object.freeze({
    i2cScan: `// Scan for devices. Change the address below if you want to check one.
await i2c.setup(100000);
const addresses = await i2c.scan();
log('I2C addresses:', addresses.map(address => '0x' + address.toString(16)));
// if (!addresses.includes(0x3C)) throw new Error('Device not found');
`,
    i2cRegister: `// Replace the address and register with those from your device datasheet.
await i2c.setup(100000);
const address = 0x3C;
const register = '00';
const value = await i2c.writeRead(address, register, 1);
log('Register value (hex):', value);
`,
    uartCommand: `// Adjust baud, command, and expected reply for your target.
await uart.setup(115200);
const reply = await uart.exchange('AT\\r\\n', 'OK', 2000);
log('UART reply:', reply);
`,
    uartListen: `// Show everything the target sends for 10 seconds without sending anything.
await uart.setup(115200);
const end = Date.now() + 10000;
while (Date.now() < end) {
    const text = await uart.read(1000);
    if (text) log(text);
}
`,
    spiId: `// Read the JEDEC ID from a compatible SPI flash on the default CS pin.
await spi.setup(1000000);
const id = await spi.writeRead('9F', 3, 0);
log('JEDEC ID (hex):', id);
`,
    gpioBlink: `// Ensure D1 is safe to drive before running.
await gpio.mode('D1', 'out');
await gpio.write('D1', 1);
await sleep(100);
await gpio.write('D1', 0);
`,
    analogRecord: `// Record A1 once a second for 10 seconds, then use Download data for a CSV file.
let samples = 0;
await every(1000, async () => {
    const volts = await analog.read('A1');
    record({ A1: volts });
    log('A1:', volts.toFixed(3), 'V');
    return ++samples < 10;
});
`,
    powerSetup: `// Check the target's voltage and current limits before enabling power.
await power.setEnabled(false);
await power.setVoltage(3.3);
await power.setCurrentLimit(500);
await power.setEnabled(true);
await sleep(500);
log('Power measurements:', await power.read());
`,
    powerDashboard: `// Reserve Power. Repeat this script on a schedule to refresh the latest telemetry.
const panel = await dashboard.create({
    id: 'adj-voltage', title: 'Adjustable output', type: 'gauge',
    unit: 'V', min: 0, max: 5, decimals: 2
});
const sample = await power.read();
await panel.update(sample.voltageAdj);
`,
    dashboardDemo: `// Simulated data only. Schedule this example to see the chart update.
const value = Math.round(Math.random() * 100);
const card = await dashboard.create({ id: 'demo-value', title: 'Value', type: 'value', unit: '%' });
const gauge = await dashboard.create({ id: 'demo-gauge', title: 'Level', type: 'gauge', unit: '%', min: 0, max: 100 });
const chart = await dashboard.create({ id: 'demo-chart', title: 'History', type: 'chart', unit: '%' });
const custom = await dashboard.create({
    id: 'demo-custom', title: 'Custom layout', type: 'custom',
    html: '<div class="label">SIMULATED LEVEL</div><div class="reading"><span data-field="value">--</span> %</div>',
    css: '.dashboard { justify-content: center; } .label { color: #a0a0ab; } .reading { color: #34c759; font-size: 32px; }'
});
await card.update(value);
await gauge.update(value);
await chart.update(value);
await custom.update({ value });
`,
    dashboardCompact: `// Simulated data. Click the pin in the title bar to change its on-top state.
const panel = await dashboard.create({
    id: 'compact', title: 'Compact reading', type: 'value', unit: '%',
    width: 260, height: 160, pinned: true, resizable: false,
    css: '.dashboard { align-items: center; justify-content: center; text-align: center; }'
});
await panel.update(Math.round(Math.random() * 100));
`,
    dashboardFonts: `// Offline font samples; no hardware is needed.
const panel = await dashboard.create({
    id: 'font-samples', title: 'Dashboard fonts', type: 'custom',
    width: 360, height: 260,
    html: '<div class="seven" data-field="digits"></div>' +
          '<div class="fourteen" data-field="letters"></div>' +
          '<div class="mono" data-field="mono"></div>',
    css: '.dashboard { gap: 16px; } ' +
         '.seven { font: 32px "DSEG7 Classic", monospace; color: #34c759; } ' +
         '.fourteen { font: 24px "DSEG14 Classic", monospace; color: #6cb6ff; } ' +
         '.mono { font: 16px "Roboto Mono", monospace; }'
});
await panel.update({ digits: '12.34', letters: 'PICO LAB', mono: 'UART 115200' });
`
});

const AUTOMATION_SNIPPETS = Object.freeze({
    'uart.setup': 'await uart.setup(115200);',
    'uart.write': "await uart.write('hello\\r\\n');",
    'uart.exchange': "await uart.exchange('AT\\r\\n', 'OK', 2000);",
    'uart.read': 'const text = await uart.read(1000);',
    'uart.readUntil': "const line = await uart.readUntil('\\n', 2000);",
    'uart.clear': 'await uart.clear();',
    'i2c.setup': 'await i2c.setup(100000);',
    'i2c.scan': 'await i2c.scan();',
    'i2c.write': "await i2c.write(0x3C, '00 FF');",
    'i2c.read': 'await i2c.read(0x3C, 1);',
    'i2c.writeRead': "await i2c.writeRead(0x3C, '00', 1);",
    'spi.setup': 'await spi.setup(1000000);',
    'spi.write': "await spi.write('9F');",
    'spi.read': 'await spi.read(1, 0);',
    'spi.writeRead': "await spi.writeRead('9F', 3, 0);",
    'gpio.mode': "await gpio.mode('D1', 'out');",
    'gpio.write': "await gpio.write('D1', 1);",
    'gpio.read': "const level = await gpio.read('D1');",
    'gpio.pull': "await gpio.pull('D1', 'up');",
    'gpio.pwm': "await gpio.pwm('D1', 1000, 50);",
    'gpio.drive': "await gpio.drive('D1', 4);",
    'analog.read': "const volts = await analog.read('A1');",
    'power.setEnabled': 'await power.setEnabled(false);',
    'power.setVoltage': 'await power.setVoltage(3.3);',
    'power.setCurrentLimit': 'await power.setCurrentLimit(500);',
    'power.read': 'const measurements = await power.read();',
    'dashboard.create': "const panel = await dashboard.create({ id: 'reading', title: 'Reading', type: 'value', unit: 'V' });\nawait panel.update(3.3);",
    sleep: 'await sleep(1000);',
    every: "await every(1000, async () => {\n    log(await analog.read('A1'));\n    // return false to stop\n});",
    record: 'record({ voltage: 3.3 });',
    log: "log('message');"
});

// The extra block lets a script use a provided name such as "record" for its own variable
function automationBody(source) {
    return `{${source}\n}`;
}

function checkAutomationSyntax(source) {
    try {
        const AsyncFunction = Object.getPrototypeOf(async function () {}).constructor;
        new AsyncFunction(...AUTOMATION_GLOBALS, automationBody(source));
        return null;
    } catch (error) {
        return error.message;
    }
}

// Finds the interfaces a script calls, ignoring comments and quoted text
function findAutomationPorts(source) {
    const code = source.replace(/\/\/.*|\/\*[\s\S]*?\*\/|(["'])(?:\\[\s\S]|(?!\1)[^\\\n])*\1/g, ' ');
    return AUTOMATION_PORTS.filter(port => new RegExp(`(?<![\\w$.])${port}\\s*\\.\\s*[a-zA-Z]`).test(code));
}

function automationCsv(rows, delimiter) {
    const columns = new Set();
    for (const { values } of rows) for (const key of values.keys()) columns.add(key);
    const cell = value => {
        let text = String(value ?? '');
        // Spreadsheets would run device text that starts like a formula
        if (typeof value === 'string' && /^[=+\-@\t\r]/.test(text) && !Number.isFinite(Number(text))) text = `'${text}`;
        return /["\r\n,;\t]/.test(text) ? `"${text.replace(/"/g, '""')}"` : text;
    };
    const lines = [['Time', ...columns].map(cell).join(delimiter)];
    for (const { time, values } of rows) {
        lines.push([new Date(time).toISOString(), ...Array.from(columns, key => cell(values.get(key)))].join(delimiter));
    }
    return lines.join('\n') + '\n';
}

// Browsers slow down timers of a page in a background tab, but not those of a worker
function createAutomationTimers() {
    const callbacks = new Map();
    let nextId = 0;
    let worker = null;
    let url = null;
    try {
        url = URL.createObjectURL(new Blob(
            ['onmessage = ({ data }) => setTimeout(() => postMessage(data.id), data.ms);'], { type: 'text/javascript' }));
        worker = new Worker(url);
        worker.onmessage = ({ data: id }) => {
            const callback = callbacks.get(id);
            callbacks.delete(id);
            if (callback) callback();
        };
    } catch (error) {
        worker = null;
    }
    return {
        set(callback, ms) {
            const id = ++nextId;
            callbacks.set(id, callback);
            if (worker) worker.postMessage({ id, ms });
            else setTimeout(() => {
                const pending = callbacks.get(id);
                callbacks.delete(id);
                if (pending) pending();
            }, ms);
            return id;
        },
        clear: id => callbacks.delete(id),
        dispose() {
            callbacks.clear();
            if (worker) worker.terminate();
            if (url) URL.revokeObjectURL(url);
        }
    };
}

// Named scripts in this browser. Storage is read again for each change because other tabs share it.
function createAutomationScripts(storage) {
    const key = 'picolab-automation-scripts';
    const oldKey = 'picolab-automation-script';
    function load() {
        const text = storage.getItem(key);
        if (text === null) {
            const source = storage.getItem(oldKey);
            return source === null ? { current: '', scripts: [] }
                : { current: 'My script', scripts: [{ name: 'My script', source }] };
        }
        const data = JSON.parse(text);
        if (!data || !Array.isArray(data.scripts)) throw new Error('the saved script list is damaged');
        const scripts = data.scripts.filter(item => item && typeof item.name === 'string' && typeof item.source === 'string');
        return { current: typeof data.current === 'string' ? data.current : '', scripts };
    }
    function update(change) {
        const data = load();
        change(data);
        data.scripts.sort((a, b) => a.name.localeCompare(b.name));
        storage.setItem(key, JSON.stringify(data));
    }
    return {
        load,
        save: (name, source) => update(data => {
            data.scripts = data.scripts.filter(item => item.name !== name).concat({ name, source });
            data.current = name;
        }),
        remove: name => update(data => {
            data.scripts = data.scripts.filter(item => item.name !== name);
            if (data.current === name) data.current = '';
        }),
        select: name => update(data => { data.current = name; })
    };
}

function createAutomationCloseGuard(dialog, needsConfirmation) {
    let approved = false;
    let closeWindow = null;
    const cancel = () => {
        closeWindow = null;
        dialog.close();
    };
    dialog.querySelector('.automation-close-cancel').addEventListener('click', cancel);
    dialog.addEventListener('cancel', event => {
        event.preventDefault();
        cancel();
    });
    dialog.addEventListener('keydown', event => {
        if (event.key === 'Escape') {
            event.preventDefault();
            cancel();
        }
    });
    dialog.querySelector('.automation-close-confirm').addEventListener('click', () => {
        const callback = closeWindow;
        closeWindow = null;
        dialog.close();
        if (callback) {
            approved = true;
            callback();
        }
    });
    return callback => {
        if (approved) {
            approved = false;
            return true;
        }
        if (!needsConfirmation()) return true;
        if (!dialog.open) {
            closeWindow = callback;
            dialog.showModal();
        }
        return false;
    };
}

function initAutomation(containerDOM) {
    const textarea = containerDOM.querySelector('.automation-editor');
    const syntax = containerDOM.querySelector('.automation-syntax');
    const examples = containerDOM.querySelector('.automation-examples');
    const loadButton = containerDOM.querySelector('.automation-load');
    const snippets = containerDOM.querySelector('.automation-snippets');
    const status = containerDOM.querySelector('.automation-status');
    const output = containerDOM.querySelector('.automation-log');
    const runButton = containerDOM.querySelector('.automation-run');
    const stopButton = containerDOM.querySelector('.automation-stop');
    const scheduleButton = containerDOM.querySelector('.automation-schedule');
    const saveButton = containerDOM.querySelector('.automation-save');
    const delayInput = containerDOM.querySelector('.automation-delay');
    const modeInput = containerDOM.querySelector('.automation-mode');
    const portInputs = containerDOM.querySelectorAll('.automation-ports input');
    const safeInput = containerDOM.querySelector('.automation-safe');
    const scriptSelect = containerDOM.querySelector('.automation-scripts');
    const saveAsButton = containerDOM.querySelector('.automation-save-as');
    const deleteButton = containerDOM.querySelector('.automation-delete');
    const importButton = containerDOM.querySelector('.automation-import');
    const importInput = containerDOM.querySelector('.automation-import-file');
    const exportButton = containerDOM.querySelector('.automation-export');
    const dataButton = containerDOM.querySelector('.automation-data');
    const scripts = createAutomationScripts({
        getItem: key => localStorage.getItem(key),
        setItem: (key, value) => localStorage.setItem(key, value)
    });
    const timers = createAutomationTimers();
    let scriptName = '';
    let suggestedName = '';
    let timer = null;
    let syntaxTimer = null;
    let worker = null;
    let workerUrl = null;
    let controller = null;
    let active = false;
    let disposed = false;
    let generation = 0;
    let reservations = new Set();
    const reservationOwner = { kind: 'automation', label: 'Automation' };
    const dashboardManager = createDashboardManager();
    let outstanding = 0;
    let stopping = false;
    let stopStatus = 'Stopped';
    let stopSafe = true;
    let lease = null;
    let records = [];
    let recordsFull = false;
    let logLines = [];
    let logTimer = null;
    const editor = initAutomationEditor(textarea, () => {
        clearTimeout(syntaxTimer);
        syntaxTimer = setTimeout(updateSyntax, 300);
    }, text => { status.textContent = text; });

    function flushLog() {
        clearTimeout(logTimer);
        logTimer = null;
        if (disposed) return;
        dataButton.textContent = records.length ? `Download data (${records.length})` : 'Download data';
        dataButton.disabled = !records.length;
        if (!logLines.length) return;
        const text = output.textContent + logLines.join('');
        logLines = [];
        output.textContent = text.length > 50000 ? text.slice(-50000) : text;
        output.scrollTop = output.scrollHeight;
    }

    // Writing each line at once would keep the page busy while a script logs a lot
    function scheduleFlush() {
        if (logTimer === null) logTimer = setTimeout(flushLog, 100);
    }

    function log(text) {
        if (disposed) return;
        logLines.push(`[${new Date().toLocaleTimeString()}] ${text}\n`);
        scheduleFlush();
    }

    function addRecord(time, row) {
        if (records.length < AUTOMATION_RECORD_LIMIT) records.push({ time, values: new Map(row) });
        else if (!recordsFull) {
            recordsFull = true;
            log(`Recording stopped at ${AUTOMATION_RECORD_LIMIT} rows`);
        }
        scheduleFlush();
    }

    function clearRecords() {
        records = [];
        recordsFull = false;
    }

    function readScripts() {
        try {
            return scripts.load();
        } catch (error) {
            log(`Could not load saved scripts: ${error.message}`);
            return { current: '', scripts: [] };
        }
    }

    function showScripts(list) {
        scriptSelect.replaceChildren(new Option('Unsaved script', ''),
            ...list.map(({ name }) => new Option(name, name)));
        scriptSelect.value = scriptName;
        deleteButton.disabled = active || !scriptName;
    }

    // Puts a script in the editor; "name" is where Save writes to, or '' to ask for a name
    function openScript(source, name) {
        portInputs.forEach(input => { input.checked = false; });
        autoPorts.clear();
        editor.setValue(source);
        scriptName = name;
        suggestedName = '';
        updateSyntax();
    }

    // Boxes ticked by the page rather than the user, cleared again when the script no longer needs them
    const autoPorts = new Set();
    portInputs.forEach(input => input.addEventListener('change', () => autoPorts.delete(input.value)));

    const saved = readScripts();
    const savedScript = saved.scripts.find(item => item.name === saved.current);
    scriptName = savedScript ? savedScript.name : '';
    editor.setValue(savedScript ? savedScript.source : AUTOMATION_EXAMPLES.i2cScan);
    let initialScript = editor.getValue();
    showScripts(saved.scripts);

    function updateSyntax() {
        clearTimeout(syntaxTimer);
        const source = editor.getValue();
        const error = checkAutomationSyntax(source);
        // Interfaces the script calls are needed anyway; others stay as the user set them
        if (!active) {
            const used = findAutomationPorts(source);
            portInputs.forEach(input => {
                if (used.includes(input.value)) {
                    if (!input.checked) autoPorts.add(input.value);
                    input.checked = true;
                } else if (autoPorts.delete(input.value)) input.checked = false;
            });
        }
        syntax.classList.toggle('invalid', !!error);
        syntax.textContent = error ? `Syntax error: ${error}` : 'Syntax OK (API and runtime errors are checked when run)';
        return !error;
    }
    loadButton.addEventListener('click', () => {
        const example = AUTOMATION_EXAMPLES[examples.value];
        if (!example) {
            status.textContent = 'Choose an example first';
            return;
        }
        if (editor.getValue().trim() && editor.getValue() !== example &&
            !confirm('Replace the current editor contents with this example?')) return;
        openScript(example, '');
        showScripts(readScripts().scripts);
        editor.focus();
        status.textContent = 'Example loaded; review it before running';
    });
    snippets.addEventListener('change', () => {
        const snippet = AUTOMATION_SNIPPETS[snippets.value];
        if (!snippet) return;
        editor.insertText(snippet);
        snippets.value = '';
        updateSyntax();
        editor.focus();
    });

    function updateControls(text) {
        flushLog();
        status.textContent = text;
        for (const control of [safeInput, scriptSelect, importButton]) control.disabled = active;
        deleteButton.disabled = active || !scriptName;
        runButton.disabled = active;
        scheduleButton.disabled = active;
        stopButton.disabled = !active;
        editor.setDisabled(active);
        delayInput.disabled = active;
        modeInput.disabled = active;
        examples.disabled = active;
        loadButton.disabled = active;
        snippets.disabled = active;
        portInputs.forEach(input => { input.disabled = active; });
    }

    function reservePorts() {
        const selected = Array.from(portInputs).filter(input => input.checked).map(input => input.value);
        const conflict = portLocks.acquire(selected, reservationOwner);
        if (conflict) {
            status.textContent = portConflictMessage(conflict);
            return false;
        }
        reservations = new Set(selected);
        uartBuffer = '';
        if (reservations.has('uart')) window.addEventListener('pico-uart-rx', onUartReceive);
        return true;
    }

    // The firmware keeps a lease for each running script. It refuses a second tab that wants the same
    // interfaces, and resets the listed outputs by itself if this page stops renewing the lease.
    const LEASE_TTL_MS = 6000;
    const LEASE_RENEW_MS = 1500;

    function leaseUrl(target, action) {
        return `/lease?${new URLSearchParams({
            action, id: target.id, ttl: LEASE_TTL_MS, ports: target.ports, pins: target.pins, adj: target.adj ? 1 : 0
        })}`;
    }

    async function sendLease(target, action) {
        const started = performance.now();
        await checkedFetch(leaseUrl(target, action), {}, true, 3000);
        target.renewed = Math.max(target.renewed, started);
    }

    function scheduleRenewal(target) {
        target.timer = timers.set(async () => {
            if (lease !== target) return;
            try {
                await sendLease(target, 'renew');
            } catch (error) {
                if (lease !== target) return;
                if (error.fromDevice || performance.now() - target.renewed > LEASE_TTL_MS) {
                    log(error.fromDevice
                        ? 'Error: the connection was interrupted for too long; the device ended this automation'
                        : 'Error: lost the connection to the device');
                    stop('Error; schedule stopped');
                    return;
                }
            }
            if (lease === target) scheduleRenewal(target);
        }, LEASE_RENEW_MS);
    }

    async function claimLease(token) {
        const ports = AUTOMATION_PORTS.reduce((mask, port, bit) => mask | (reservations.has(port) ? 1 << bit : 0), 0);
        if (!ports) return true;
        const target = {
            id: (crypto.getRandomValues(new Uint32Array(1))[0] | 1) >>> 0,
            ports, pins: 0, adj: false, knownPins: 0, knownAdj: false,
            safe: safeInput.checked, renewed: performance.now(), timer: null
        };
        let failure = null;
        outstanding++;
        try {
            await sendLease(target, 'start');
            lease = target;
            scheduleRenewal(target);
        } catch (error) {
            failure = error;
        }
        outstanding--;
        if (token !== generation) {
            if (stopping && !outstanding) finishStop();
            return false;
        }
        if (failure) {
            stop(`Not started: ${failure.message}`, false);
            return false;
        }
        return true;
    }

    // Tells the firmware which outputs to reset before the script changes them
    async function markOutput(pins, adj) {
        const target = lease;
        if (!target || !target.safe) return;
        target.pins |= pins;
        target.adj = target.adj || adj;
        if ((target.knownPins & pins) === pins && (target.knownAdj || !adj)) return;
        await sendLease(target, 'renew');
        target.knownPins |= pins;
        target.knownAdj = target.knownAdj || adj;
    }

    async function finishStop() {
        const ended = lease;
        lease = null;
        if (ended) {
            timers.clear(ended.timer);
            const outputs = AUTOMATION_PIN_NAMES.filter((name, bit) => ended.pins & (1 << bit)).map(name => `${name} to input`);
            if (ended.adj) outputs.push('ADJ off');
            const reset = stopSafe && outputs.length > 0;
            try {
                await sendLease(ended, reset ? 'safe' : 'end');
                if (reset) {
                    log(`Made safe: ${outputs.join(', ')}`);
                    if (ended.adj) updateKnownPowerSetting('enabled', false);
                }
            } catch (error) {
                if (reset) log(`Could not confirm the safe state (${outputs.join(', ')}); check the hardware: ${error.message}`);
            }
        }
        portLocks.release(reservationOwner);
        window.removeEventListener('pico-uart-rx', onUartReceive);
        reservations = new Set();
        stopping = false;
        active = false;
        if (disposed) timers.dispose();
        else updateControls(stopStatus);
    }

    function stop(text, safe = true) {
        generation++;
        timers.clear(timer);
        timer = null;
        if (controller) controller.abort();
        controller = null;
        if (worker) worker.terminate();
        worker = null;
        if (workerUrl) URL.revokeObjectURL(workerUrl);
        workerUrl = null;
        if (!active || stopping) return;
        stopping = true;
        stopStatus = text;
        stopSafe = safe;
        if (!disposed) updateControls(safe ? 'Stopping; waiting for current operations' : 'Finishing');
        if (!outstanding) finishStop();
    }

    const busLogger = { addRow() {} };
    function integer(value, min, max, label) {
        if (!Number.isInteger(value) || value < min || value > max) {
            throw new Error(`${label} must be an integer from ${min} to ${max}`);
        }
        return value;
    }
    function hexBytes(value, required = false) {
        if (typeof value !== 'string' || (value.trim() && !/^(?:[0-9a-f]{2})+(?:\s+(?:[0-9a-f]{2})+)*$/i.test(value.trim()))) {
            throw new Error('TX must contain complete hexadecimal byte pairs');
        }
        const result = value.replace(/\s+/g, '').toUpperCase();
        if (result.length > 256 || (required && !result)) throw new Error('TX must contain 1 to 128 bytes');
        return result;
    }
    function uartText(value) {
        if (typeof value !== 'string' || !value || new TextEncoder().encode(value).length > 512) {
            throw new Error('UART text must contain 1 to 512 UTF-8 bytes');
        }
        return value;
    }
    async function checkedFetch(url, options = {}, json = false, timeoutMs = 10000) {
        const requestController = new AbortController();
        const timeout = setTimeout(() => requestController.abort(), timeoutMs);
        try {
            const response = await fetch(url, { ...options, headers: DEVICE_HEADERS, signal: requestController.signal });
            if (!response.ok) throw new Error(`HTTP ${response.status}`);
            if (json) {
                const result = await response.json();
                if (result.error) throw Object.assign(new Error(result.error), { fromDevice: true });
                if (result.status !== 'ok') throw new Error('Invalid device response');
            }
        } finally {
            clearTimeout(timeout);
        }
    }
    async function sendUartText(text) {
        try {
            await checkedFetch('/uart_tx', { method: 'POST', body: text }, true);
        } catch (error) {
            throw new Error(`UART send failed; some or all bytes may have been sent. Check before retrying: ${error.message}`);
        }
    }

    // Live readings come from telemetry frames. After a change, frames already on their way still
    // show the old state, so reads wait until later ones have arrived.
    let telemetryFrames = 0;
    const freshAfter = { gpio: null, power: null };
    const telemetryWaiters = new Set();
    function onTelemetryFrame() {
        telemetryFrames++;
        for (const wake of Array.from(telemetryWaiters)) wake();
    }
    function markChanged(port) {
        freshAfter[port] = { frame: telemetryFrames + 2, time: performance.now() + 25 };
    }
    async function freshTelemetry(port, signal) {
        const label = port === 'gpio' ? 'GPIO' : port === 'power' ? 'Power' : 'Analog';
        const deadline = performance.now() + WATCHDOG_TIMEOUT_MS;
        for (;;) {
            if (signal.aborted) throw new Error('Stopped');
            if (!lastMainTelemetryTime || Date.now() - lastMainTelemetryTime > WATCHDOG_TIMEOUT_MS) {
                throw new Error(`${label} telemetry is unavailable or stale`);
            }
            if (port !== 'gpio' && captureActive) {
                throw new Error(`${label} readings pause while the oscilloscope or logic analyzer is capturing`);
            }
            const after = freshAfter[port];
            if (!after || (telemetryFrames >= after.frame && performance.now() >= after.time)) return;
            if (performance.now() > deadline) throw new Error(`${label} telemetry did not update after the last change`);
            await new Promise(resolve => {
                const wake = () => {
                    clearTimeout(timeoutId);
                    telemetryWaiters.delete(wake);
                    signal.removeEventListener('abort', wake);
                    resolve();
                };
                const timeoutId = setTimeout(wake, 200);
                telemetryWaiters.add(wake);
                signal.addEventListener('abort', wake, { once: true });
            });
        }
    }

    // Received UART text is kept from the start of the run until a script reads it
    const UART_BUFFER_LIMIT = 65536;
    let uartBuffer = '';
    let uartDropped = false;
    let uartWake = null;
    let uartReading = false;
    function onUartReceive(event) {
        uartBuffer += event.detail;
        if (uartBuffer.length > UART_BUFFER_LIMIT) {
            uartBuffer = uartBuffer.slice(-UART_BUFFER_LIMIT);
            if (!uartDropped) log('UART receive buffer is full; the oldest text was dropped');
            uartDropped = true;
        }
        if (uartWake) uartWake();
    }
    // "match" returns how many characters to take from the text, or 0 to keep waiting
    function takeUart(match, timeoutMs, signal) {
        return new Promise((resolve, reject) => {
            const finish = (settle, value) => {
                timers.clear(timeoutId);
                signal.removeEventListener('abort', onAbort);
                uartWake = null;
                settle(value);
            };
            const check = () => {
                let length;
                try {
                    length = match(uartBuffer);
                } catch (error) {
                    finish(reject, error);
                    return;
                }
                if (!length) return;
                const text = uartBuffer.slice(0, length);
                uartBuffer = uartBuffer.slice(length);
                uartDropped = false;
                finish(resolve, text);
            };
            const onAbort = () => finish(reject, new Error('Stopped'));
            const timeoutId = timers.set(() => finish(resolve, null), Math.max(0, timeoutMs));
            uartWake = check;
            signal.addEventListener('abort', onAbort, { once: true });
            if (signal.aborted) onAbort();
            else check();
        });
    }
    async function readUart(method, args, signal) {
        if (uartReading) throw new Error('Another UART read is still waiting; use await');
        const exchange = method === 'uart.exchange';
        const text = exchange ? uartText(args[0]) : '';
        const expected = method === 'uart.read' ? null : args[exchange ? 1 : 0];
        if (expected !== null && (typeof expected !== 'string' || !expected)) {
            throw new Error('Expected UART text must not be empty');
        }
        const timeout = integer(args[args.length - 1], 1, 60000, 'Timeout');
        const deadline = performance.now() + timeout;
        uartReading = true;
        try {
            if (exchange) {
                uartBuffer = '';
                await sendUartText(text);
            }
            const received = await takeUart(buffer => {
                if (exchange && buffer.length > 8192) throw new Error('UART response exceeded 8192 characters');
                if (expected === null) return buffer.length;
                const index = buffer.indexOf(expected);
                if (index < 0) return 0;
                return exchange ? buffer.length : index + expected.length;
            }, deadline - performance.now(), signal);
            if (received === null && expected !== null) throw new Error('UART response timeout');
            return received || '';
        } finally {
            uartReading = false;
        }
    }

    async function execute(method, args, signal) {
        if (signal.aborted) throw new Error('Stopped');
        const port = method.split('.')[0];
        if (port === 'dashboard') {
            if (method === 'dashboard.create') return dashboardManager.create(args[0]);
            if (method === 'dashboard.update') return dashboardManager.update(args[0], args[1]);
            if (method === 'dashboard.close') return dashboardManager.close(args[0]);
            throw new Error(`Unknown API: ${method}`);
        }
        if (method === 'analog.read') {
            const channel = args[0];
            if (typeof channel !== 'string' || !/^A[1-4]$/.test(channel)) throw new Error('Channel must be A1 to A4');
            if (Number(channel.slice(1)) > ADC_CHANNELS) throw new Error(`${channel} is unavailable on this board`);
            await freshTelemetry('analog', signal);
            return LiveTelemetry.A[channel];
        }
        if (!AUTOMATION_PORTS.includes(port)) throw new Error(`Unknown API: ${method}`);
        if (!reservations.has(port)) throw new Error(`${port.toUpperCase()} was not reserved before starting; select it under Reserve`);
        if (port === 'gpio') {
            const pin = args[0];
            if (typeof pin !== 'string' || !/^D[1-8]$/.test(pin)) throw new Error('Pin must be D1 to D8');
            if (method === 'gpio.read') {
                await freshTelemetry('gpio', signal);
                return LiveTelemetry.D[pin];
            }
            const index = Number(pin.slice(1)) - 1;
            const query = new URLSearchParams({ pin: String(index) });
            let endpoint = '/config';
            if (method === 'gpio.mode') {
                if (!['in', 'out', 'pwm'].includes(args[1])) throw new Error('Mode must be in, out, or pwm');
                query.set('mode', args[1]);
            } else if (method === 'gpio.write') {
                if (args[1] !== 0 && args[1] !== 1) throw new Error('GPIO level must be 0 or 1');
                endpoint = '/toggle';
                query.set('state', String(args[1]));
            } else if (method === 'gpio.pull') {
                if (!['up', 'hi-z'].includes(args[1])) throw new Error('Pull must be up or hi-z');
                query.set('pull', args[1]);
            } else if (method === 'gpio.pwm') {
                query.set('mode', 'pwm');
                query.set('pwm_freq', String(integer(args[1], 1, 1000000, 'PWM frequency')));
                query.set('pwm_duty', String(integer(args[2], 0, 100, 'PWM duty')));
            } else if (method === 'gpio.drive') {
                if (![2, 4, 8, 12].includes(args[1])) throw new Error('Drive must be 2, 4, 8, or 12 mA');
                query.set('drive', String(args[1]));
            } else throw new Error(`Unknown API: ${method}`);
            if (endpoint === '/toggle' || ['out', 'pwm'].includes(query.get('mode'))) {
                await markOutput(1 << index, false);
                if (signal.aborted) throw new Error('Stopped');
            }
            markGpioAutomationChange(pin);
            try {
                await checkedFetch(`${endpoint}?${query}`, {}, true);
            } finally {
                markChanged('gpio');
            }
            return;
        }
        if (port === 'power') {
            if (!HAS_ADJ_RAIL) throw new Error('Adjustable power is unavailable on this board');
            if (!lastMainTelemetryTime || Date.now() - lastMainTelemetryTime > WATCHDOG_TIMEOUT_MS) {
                throw new Error('Power telemetry is unavailable or stale');
            }
            if (method === 'power.read') {
                await freshTelemetry('power', signal);
                const { i5, i3, ip, vp } = LiveTelemetry.PSU;
                return { current5v: i5, current3v3: i3, currentAdj: ip, voltageAdj: vp / 1000 };
            }
            let key, value, parameter;
            if (method === 'power.setEnabled') {
                if (typeof args[0] !== 'boolean') throw new Error('Enabled must be true or false');
                key = 'enabled'; value = args[0]; parameter = `state=${value ? 1 : 0}`;
            } else if (method === 'power.setVoltage') {
                value = args[0];
                if (typeof value !== 'number' || !Number.isFinite(value) || value < 0.8 || value > 5) {
                    throw new Error('Voltage must be 0.8 to 5.0 V');
                }
                if (Math.abs(value * 100 - Math.round(value * 100)) > 1e-8) {
                    throw new Error('Voltage must use 0.01 V increments');
                }
                key = 'setVoltage'; parameter = `voltage=${value}`;
            } else if (method === 'power.setCurrentLimit') {
                value = integer(args[0], 50, 500, 'Current limit');
                if (value % 50 !== 0) throw new Error('Current limit must be a multiple of 50 mA');
                key = 'setLimit'; parameter = `limit=${value}`;
            } else throw new Error(`Unknown API: ${method}`);
            await markOutput(0, true);
            if (signal.aborted) throw new Error('Stopped');
            try {
                await checkedFetch(`/power?output=adj&${parameter}`, {}, true);
            } catch (error) {
                updateKnownPowerSetting(key, null);
                throw error;
            } finally {
                markChanged('power');
            }
            updateKnownPowerSetting(key, value);
            return;
        }
        if (method === 'uart.setup') {
            const baud = integer(args[0], 300, 2000000, 'Baud');
            await checkedFetch(`/uart?action=setup&baud=${baud}`, {}, true);
            return;
        }
        if (method === 'uart.write') {
            await sendUartText(uartText(args[0]));
            return;
        }
        if (method === 'uart.clear') {
            uartBuffer = '';
            return;
        }
        if (['uart.read', 'uart.readUntil', 'uart.exchange'].includes(method)) return readUart(method, args, signal);

        const [bus, action] = method.split('.');
        if (bus !== 'i2c' && bus !== 'spi') throw new Error(`Unknown API: ${method}`);
        let url = `/${bus}?action=`;
        if (action === 'setup') {
            const baud = integer(args[0], 5000, bus === 'i2c' ? 1000000 : 10000000, 'Baud');
            url += `setup&baud=${baud}`;
        } else if (bus === 'i2c' && action === 'scan') {
            url += 'scan';
        } else {
            let index = 0;
            let address = '';
            if (bus === 'i2c') address = `&addr=${integer(args[index++], 0x08, 0x77, 'I2C address')}`;
            if (action === 'write') url += `write${address}&data=${hexBytes(args[index])}`;
            else if (action === 'read') {
                const length = integer(args[index++], bus === 'i2c' ? 1 : 0, 128, 'RX length');
                const pad = bus === 'spi' ? `&send=${integer(args[index], 0, 255, 'Pad')}` : '';
                url += `read${address}&rlen=${length}${pad}`;
            } else if (action === 'writeRead') {
                const tx = hexBytes(args[index++], bus === 'i2c');
                const length = integer(args[index++], bus === 'i2c' ? 1 : 0, 128, 'RX length');
                const pad = bus === 'spi' ? `&send=${integer(args[index], 0, 255, 'Pad')}` : '';
                url += `writeread${address}&data=${tx}&rlen=${length}${pad}`;
            } else throw new Error(`Unknown API: ${method}`);
        }
        const payload = await requestBusWithEvent({
            busType: bus, url, operation: action, requestText: '', logger: busLogger, signal,
            defaultBaud: action === 'setup' ? null : bus === 'i2c' ? '100000' : '1000000'
        });
        if (action === 'scan') {
            if (!Array.isArray(payload.found)) throw new Error('Invalid I2C scan response');
            return payload.found;
        }
        if (action === 'read' || action === 'writeRead') {
            if (typeof payload.rx !== 'string') throw new Error('Invalid bus read response');
            return payload.rx;
        }
        return payload.bytes;
    }

    function startRun(source, repeatDelay, token) {
        if (token !== generation) return;
        controller = new AbortController();
        const signal = controller.signal;
        try {
            workerUrl = URL.createObjectURL(new Blob([`(${automationWorkerMain.toString()})()`], { type: 'text/javascript' }));
            worker = new Worker(workerUrl);
        } catch (error) {
            log(`Could not start script: ${error.message}`);
            stop('Error');
            return;
        }
        const currentWorker = worker;
        let pendingCalls = 0;
        updateControls('Running');
        log('Started');
        currentWorker.onmessage = async ({ data }) => {
            if (token !== generation) return;
            if (data.type === 'log') log(data.text);
            else if (data.type === 'record') addRecord(data.time, data.row);
            else if (data.type === 'call') {
                pendingCalls++;
                outstanding++;
                try {
                    const value = await execute(data.method, data.args, signal);
                    if (token === generation) currentWorker.postMessage({ type: 'result', id: data.id, value });
                } catch (error) {
                    if (token === generation) currentWorker.postMessage({ type: 'result', id: data.id, error: error.message || String(error) });
                } finally {
                    pendingCalls--;
                    outstanding--;
                    if (stopping && !outstanding) finishStop();
                }
            } else if (data.type === 'done') {
                if (pendingCalls) {
                    log('Error: script finished with pending API calls; use await');
                    stop('Error; schedule stopped');
                    return;
                }
                log('Finished');
                controller.abort();
                currentWorker.terminate();
                worker = null;
                URL.revokeObjectURL(workerUrl);
                workerUrl = null;
                controller = null;
                if (repeatDelay !== null) {
                    updateControls(`Waiting ${repeatDelay / 1000}s for next run`);
                    timer = timers.set(() => startRun(source, repeatDelay, token), repeatDelay);
                } else stop('Finished', false);
            } else if (data.type === 'error') {
                log(data.error);
                stop('Error; schedule stopped');
            }
        };
        currentWorker.onerror = event => {
            if (token !== generation) return;
            log(`Worker error: ${event.message}`);
            stop('Error; schedule stopped');
        };
        currentWorker.postMessage({
            type: 'run', source: automationBody(source), recordLimit: AUTOMATION_RECORD_LIMIT
        });
    }

    // Reserves the interfaces here and on the device; returns a run token, or null if that failed
    async function begin() {
        if (!reservePorts()) return null;
        active = true;
        const token = ++generation;
        updateControls('Starting');
        if (!await claimLease(token)) return null;
        clearRecords();
        return token;
    }

    runButton.addEventListener('click', async () => {
        if (!updateSyntax()) {
            status.textContent = 'Fix the syntax error before running';
            editor.focus();
            return;
        }
        const source = editor.getValue();
        const token = await begin();
        if (token !== null) startRun(source, null, token);
    });
    scheduleButton.addEventListener('click', async () => {
        if (!updateSyntax()) {
            status.textContent = 'Fix the syntax error before scheduling';
            editor.focus();
            return;
        }
        const seconds = Number(delayInput.value);
        const repeating = modeInput.value === 'repeat';
        if (delayInput.value.trim() === '' || !Number.isFinite(seconds) || seconds < (repeating ? 0.1 : 0) || seconds > 2147483) {
            status.textContent = `Delay must be ${repeating ? '0.1' : '0'} to 2147483 seconds`;
            return;
        }
        const delay = Math.round(seconds * 1000);
        const source = editor.getValue();
        const token = await begin();
        if (token === null) return;
        updateControls(`Waiting ${seconds}s`);
        timer = timers.set(() => startRun(source, repeating ? delay : null, token), delay);
    });
    stopButton.addEventListener('click', () => { stop('Stopped'); log('Stopped'); });
    function saveScript(name) {
        try {
            scripts.save(name, editor.getValue());
        } catch (error) {
            status.textContent = `Could not save script: ${error.message}`;
            return;
        }
        scriptName = name;
        initialScript = editor.getValue();
        showScripts(readScripts().scripts);
        status.textContent = `Script "${name}" saved in this browser`;
    }
    function saveScriptAs() {
        const answer = prompt('Script name', suggestedName || scriptName || 'My script');
        const name = answer === null ? '' : answer.trim().slice(0, 100);
        if (!name) return;
        if (name !== scriptName && readScripts().scripts.some(item => item.name === name) &&
            !confirm(`Replace the saved script "${name}"?`)) return;
        saveScript(name);
    }
    function mayReplaceScript() {
        return editor.getValue() === initialScript || !editor.getValue().trim() ||
            confirm('Unsaved changes will be lost. Continue?');
    }
    function downloadFile(name, parts, type) {
        const link = document.createElement('a');
        link.href = URL.createObjectURL(new Blob(parts, { type }));
        link.download = name;
        link.click();
        setTimeout(() => URL.revokeObjectURL(link.href), 0);
    }
    saveButton.addEventListener('click', () => {
        if (scriptName) saveScript(scriptName);
        else saveScriptAs();
    });
    saveAsButton.addEventListener('click', saveScriptAs);
    deleteButton.addEventListener('click', () => {
        if (!scriptName || !confirm(`Delete the saved script "${scriptName}"? Its text stays in the editor.`)) return;
        try {
            scripts.remove(scriptName);
        } catch (error) {
            status.textContent = `Could not delete script: ${error.message}`;
            return;
        }
        status.textContent = `Script "${scriptName}" deleted`;
        suggestedName = scriptName;
        scriptName = '';
        initialScript = null;
        showScripts(readScripts().scripts);
    });
    scriptSelect.addEventListener('change', () => {
        const list = readScripts().scripts;
        const chosen = list.find(item => item.name === scriptSelect.value);
        if (!chosen || !mayReplaceScript()) {
            showScripts(list);
            return;
        }
        openScript(chosen.source, chosen.name);
        initialScript = editor.getValue();
        showScripts(list);
        try {
            scripts.select(chosen.name);
        } catch (error) {
            log(`Could not remember the selected script: ${error.message}`);
        }
        status.textContent = `Script "${chosen.name}" opened`;
    });
    importButton.addEventListener('click', () => importInput.click());
    importInput.addEventListener('change', async () => {
        const file = importInput.files[0];
        importInput.value = '';
        if (!file) return;
        try {
            if (file.size > 1000000) throw new Error('the file is larger than 1 MB');
            const source = await file.text();
            if (disposed || active || !mayReplaceScript()) return;
            openScript(source, '');
            suggestedName = file.name.replace(/\.[^.]*$/, '');
            showScripts(readScripts().scripts);
            status.textContent = `Imported ${file.name}; review it before running`;
        } catch (error) {
            if (!disposed) status.textContent = `Could not import script: ${error.message}`;
        }
    });
    exportButton.addEventListener('click', () => {
        const name = (scriptName || suggestedName || 'automation').replace(/[\\/:*?"<>|]/g, '_');
        downloadFile(`${name}.js`, [editor.getValue()], 'text/javascript');
    });
    dataButton.addEventListener('click', () => {
        // The mark at the start makes spreadsheets read the file as UTF-8
        if (records.length) {
            downloadFile(`automation_${Date.now()}.csv`, ['\uFEFF', automationCsv(records, getCsvDelimiter())], 'text/csv');
        }
    });
    window.addEventListener('pico-telemetry-update', onTelemetryFrame);
    // The device would notice a closed page by itself, but only after the lease runs out
    const onPageHide = () => {
        if (!lease) return;
        fetch(leaseUrl(lease, lease.pins || lease.adj ? 'safe' : 'end'), { headers: DEVICE_HEADERS, keepalive: true }).catch(() => {});
    };
    window.addEventListener('pagehide', onPageHide);
    const onBeforeUnload = event => {
        if (!active && editor.getValue() === initialScript) return;
        event.preventDefault();
        event.returnValue = '';
    };
    window.addEventListener('beforeunload', onBeforeUnload);
    updateSyntax();
    updateControls('Idle');

    const beforeClose = createAutomationCloseGuard(
        containerDOM.querySelector('.automation-close-dialog'),
        () => active || editor.getValue() !== initialScript
    );
    return {
        beforeClose,
        dispose: () => {
            stop('Stopped');
            disposed = true;
            if (!active) timers.dispose();
            clearTimeout(logTimer);
            window.removeEventListener('pico-telemetry-update', onTelemetryFrame);
            window.removeEventListener('pagehide', onPageHide);
            dashboardManager.dispose();
            editor.dispose();
            clearTimeout(syntaxTimer);
            window.removeEventListener('beforeunload', onBeforeUnload);
        }
    };
}
