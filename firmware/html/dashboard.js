function createDashboardManager() {
    const panels = new Map();
    const maxPanels = 12;
    const pinnedPanels = [];
    const baseCss = `
        :host { display: block; height: 100%; color: #e5e5ea;
            --dashboard-accent: var(--term-accent-color, #0d84fa);
            font: 13px -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; }
        * { box-sizing: border-box; }
        .dashboard { height: 100%; min-height: 0; overflow: auto; padding: 14px;
            display: flex; flex-direction: column; justify-content: center; gap: 8px; }
        .value-line { display: flex; align-items: baseline; gap: 8px; min-width: 0; }
        .value { font-size: 34px; font-weight: 600; overflow-wrap: anywhere; }
        .unit, .range { color: #a0a0ab; font-size: 12px; }
        .meter { height: 10px; background: rgba(255,255,255,.12); border-radius: 6px; overflow: hidden; }
        .meter-fill { height: 100%; width: 0; background: var(--dashboard-accent); border-radius: inherit; }
        .plot { flex: 1; min-height: 45px; width: 100%; }
        .plot-line { fill: none; stroke: var(--dashboard-accent); stroke-width: 2;
            vector-effect: non-scaling-stroke; stroke-linejoin: round; stroke-linecap: round; }
    `;

    function text(value, label, limit) {
        if (typeof value !== 'string' || value.length > limit) {
            throw new Error(`${label} must be a string of at most ${limit} characters`);
        }
        return value;
    }

    function normalize(options) {
        if (!options || typeof options !== 'object' || Array.isArray(options)) {
            throw new Error('Dashboard options must be an object');
        }
        const id = text(options.id, 'Dashboard id', 40);
        if (!/^[a-zA-Z0-9_-]+$/.test(id)) throw new Error('Dashboard id must contain only letters, digits, _ or -');
        const type = options.type === undefined ? 'value' : options.type;
        if (!['value', 'gauge', 'chart', 'custom'].includes(type)) throw new Error('Unknown dashboard type');
        const title = text(options.title === undefined ? id : options.title, 'Title', 100);
        const unit = text(options.unit === undefined ? '' : options.unit, 'Unit', 30);
        const html = text(options.html === undefined ? '' : options.html, 'HTML', 16000);
        const css = text(options.css === undefined ? '' : options.css, 'CSS', 16000);
        if (type === 'custom' && !html.trim()) throw new Error('Custom dashboards require HTML');
        const min = options.min === undefined ? 0 : options.min;
        const max = options.max === undefined ? 100 : options.max;
        if (typeof min !== 'number' || typeof max !== 'number' ||
            !Number.isFinite(min) || !Number.isFinite(max) || max <= min || !Number.isFinite(max - min)) {
            throw new Error('Dashboard min and max must be finite numbers with min < max');
        }
        const dimension = (value, fallback, label) => {
            if (value === undefined) return fallback;
            if (!Number.isInteger(value) || value < 160 || value > 2000) {
                throw new Error(`${label} must be an integer from 160 to 2000`);
            }
            return value;
        };
        const width = dimension(options.width, 300, 'Width');
        const height = dimension(options.height, type === 'chart' ? 240 : 180, 'Height');
        const decimals = options.decimals === undefined ? null : options.decimals;
        if (decimals !== null && (!Number.isInteger(decimals) || decimals < 0 || decimals > 6)) {
            throw new Error('Decimals must be an integer from 0 to 6');
        }
        const pinned = options.pinned === undefined ? false : options.pinned;
        const resizable = options.resizable === undefined ? true : options.resizable;
        if (typeof pinned !== 'boolean' || typeof resizable !== 'boolean') {
            throw new Error('Dashboard pinned and resizable options must be booleans');
        }
        return { id, type, title, unit, html, css, min, max, width, height, decimals, pinned, resizable };
    }

    function scalar(value) {
        if (value === null) return '—';
        if (typeof value === 'string' && value.length <= 2000) return value;
        if (typeof value === 'boolean' || (typeof value === 'number' && Number.isFinite(value))) return String(value);
        throw new Error('Dashboard values must be finite numbers, booleans, null, or strings of at most 2000 characters');
    }

    function format(value, decimals) {
        return typeof value === 'number' && decimals !== null ? value.toFixed(decimals) : scalar(value);
    }

    function render(panel) {
        const { config, root } = panel;
        root.textContent = '';
        const style = document.createElement('style');
        style.textContent = `${baseCss}\n${config.css}`;
        root.appendChild(style);
        const content = document.createElement('div');
        content.className = 'dashboard';
        if (config.type === 'custom') {
            content.innerHTML = config.html;
        } else {
            content.innerHTML = '<div class="value-line"><span class="value">—</span><span class="unit"></span></div>';
            content.querySelector('.unit').textContent = config.unit;
            if (config.type === 'gauge') {
                content.insertAdjacentHTML('beforeend', '<div class="meter"><div class="meter-fill"></div></div><div class="range"></div>');
                content.querySelector('.range').textContent = `${config.min} – ${config.max} ${config.unit}`.trim();
            } else if (config.type === 'chart') {
                content.insertAdjacentHTML('beforeend', '<svg class="plot" viewBox="0 0 300 100" preserveAspectRatio="none" aria-label="Recent values"><polyline class="plot-line"></polyline></svg>');
            }
        }
        root.appendChild(content);
    }

    function initialPosition(width, height) {
        const windows = Array.from(panels.values(), panel => panel.win);
        const xs = [8, ...windows.map(win => win.x + win.width + 10)].sort((a, b) => a - b);
        const ys = [38, ...windows.map(win => win.y + win.height + 10)].sort((a, b) => a - b);
        for (const y of ys) {
            for (const x of xs) {
                if (x + width + 2 > window.innerWidth || y + height + 2 > window.innerHeight) continue;
                if (windows.every(win => x >= win.x + win.width + 2 || x + width + 2 <= win.x ||
                    y >= win.y + win.height + 2 || y + height + 2 <= win.y)) return { x, y };
            }
        }
        const offset = (windows.length % 8) * 24;
        return {
            x: Math.max(0, Math.min(window.innerWidth - width - 2, 20 + offset)),
            y: Math.max(30, Math.min(window.innerHeight - height - 2, 45 + offset))
        };
    }

    function orderPinned(panel) {
        const index = pinnedPanels.indexOf(panel);
        if (index !== -1) pinnedPanels.splice(index, 1);
        if (panel.pinned) pinnedPanels.push(panel);
        pinnedPanels.forEach((item, position) => {
            item.win.window.style.setProperty('--dashboard-stack', String(2147483000 + position));
        });
    }

    function setPinned(panel, pinned) {
        panel.pinned = pinned;
        panel.win.window.classList.toggle('dashboard-pinned', pinned);
        panel.pinButton.setAttribute('aria-pressed', String(pinned));
        const label = pinned ? 'Unpin dashboard' : 'Pin dashboard on top';
        panel.pinButton.setAttribute('aria-label', label);
        panel.pinButton.title = label;
        orderPinned(panel);
    }

    function create(options) {
        const config = normalize(options);
        const existing = panels.get(config.id);
        if (existing) {
            if (JSON.stringify(existing.config) !== JSON.stringify(config)) {
                const old = existing.config;
                existing.config = config;
                existing.history = [];
                existing.win.setTitle(config.title);
                render(existing);
                existing.win.window.classList.toggle('no-resize', !config.resizable);
                if (old.pinned !== config.pinned) setPinned(existing, config.pinned);
                if (old.width !== config.width || old.height !== config.height ||
                    (old.resizable && !config.resizable)) {
                    existing.win.resize(
                        Math.min(config.width, Math.max(160, window.innerWidth - 2)),
                        Math.min(config.height, Math.max(120, window.innerHeight - 32))
                    );
                    keepVisible();
                }
            }
            return config.id;
        }
        if (panels.size >= maxPanels) throw new Error(`At most ${maxPanels} dashboards can be open`);
        const width = Math.min(config.width, Math.max(1, window.innerWidth - 2));
        const height = Math.min(config.height, Math.max(1, window.innerHeight - 32));
        const host = document.createElement('div');
        host.className = 'dashboard-window-content';
        const panel = { config, host, root: host.attachShadow({ mode: 'open' }), history: [],
            win: null, pinned: false, pinButton: null };
        render(panel);
        const { x, y } = initialPosition(width, height);
        panel.win = new WinBox({
            title: config.title, mount: host, width, height, x, y, top: 30,
            minwidth: Math.min(160, width), minheight: Math.min(120, height),
            class: ['no-full', 'no-max', 'no-min', 'dashboard-window', ...(config.resizable ? [] : ['no-resize'])],
            background: '#333',
            onfocus() { if (panel.win && panel.pinned) orderPinned(panel); },
            onclose() {
                panel.pinned = false;
                orderPinned(panel);
                panels.delete(config.id);
                return false;
            }
        });
        const controls = panel.win.window.querySelector('.wb-control');
        const pinButton = document.createElement('button');
        pinButton.type = 'button';
        pinButton.className = 'dashboard-pin';
        pinButton.addEventListener('click', event => {
            event.stopPropagation();
            setPinned(panel, !panel.pinned);
            panel.win.focus();
        });
        controls.insertBefore(pinButton, controls.querySelector('.wb-close'));
        panel.pinButton = pinButton;
        setPinned(panel, config.pinned);
        panels.set(config.id, panel);
        return config.id;
    }

    function get(id) {
        const panel = panels.get(id);
        if (!panel) throw new Error(`Dashboard "${id}" is not open`);
        return panel;
    }

    function update(id, value) {
        const panel = get(id);
        const { config, root } = panel;
        if (config.type === 'custom') {
            if (!value || typeof value !== 'object' || Array.isArray(value)) {
                throw new Error('Custom dashboard update must be an object of field values');
            }
            const fields = Array.from(root.querySelectorAll('[data-field]'));
            const entries = Object.entries(value).map(([name, item]) => {
                const targets = fields.filter(field => field.getAttribute('data-field') === name);
                if (!targets.length) throw new Error(`Dashboard field "${name}" was not found`);
                return [targets, scalar(item)];
            });
            for (const [targets, content] of entries) targets.forEach(target => { target.textContent = content; });
            return;
        }
        if ((config.type === 'gauge' || config.type === 'chart') &&
            (typeof value !== 'number' || !Number.isFinite(value))) {
            throw new Error(`${config.type} dashboard requires a finite number`);
        }
        root.querySelector('.value').textContent = format(value, config.decimals);
        if (config.type === 'gauge') {
            const fraction = Math.max(0, Math.min(1, (value - config.min) / (config.max - config.min)));
            root.querySelector('.meter-fill').style.width = `${fraction * 100}%`;
        } else if (config.type === 'chart') {
            panel.history.push(value);
            if (panel.history.length > 120) panel.history.shift();
            const low = Math.min(...panel.history);
            const high = Math.max(...panel.history);
            const span = high - low;
            const points = panel.history.map((item, index) => {
                const x = panel.history.length === 1 ? 150 : index * 300 / (panel.history.length - 1);
                const y = span && Number.isFinite(span) ? 95 - (item - low) / span * 90 : 50;
                return `${x},${y}`;
            });
            if (points.length === 1) points.push(points[0]);
            root.querySelector('.plot-line').setAttribute('points', points.join(' '));
        }
    }

    function close(id) { get(id).win.close(); }
    function keepVisible() {
        for (const { win, config } of panels.values()) {
            const width = Math.min(config.resizable ? win.width : config.width, Math.max(160, window.innerWidth - 2));
            const height = Math.min(config.resizable ? win.height : config.height, Math.max(120, window.innerHeight - 32));
            if (width !== win.width || height !== win.height) win.resize(width, height);
            const x = Math.max(0, Math.min(win.x, window.innerWidth - win.width - 2));
            const y = Math.max(30, Math.min(win.y, window.innerHeight - win.height - 2));
            if (x !== win.x || y !== win.y) win.move(x, y);
        }
    }
    window.addEventListener('resize', keepVisible);
    return {
        create, update, close,
        dispose() {
            window.removeEventListener('resize', keepVisible);
            for (const panel of Array.from(panels.values())) panel.win.close();
        }
    };
}
