function initCommandSlots(containerDOM, port, { getCurrent, loadCommand, isValid, send, summarize, preview = summarize, getParentWindow }) {
    const host = containerDOM.querySelector('.command-slots');
    const portStatus = containerDOM.querySelector('.port-status');
    const storageKey = `picolab-command-slots-${port}`;
    const slotCount = 8;
    let slots = Array(slotCount).fill(null);
    let repeat = null;
    let editing = null;
    let draft = null;
    let disposed = false;
    let automationReserved;
    let slotWindow = null;
    let message = '';

    host.innerHTML = `
        <div class="slot-quick-bar">
            <button type="button" class="action-btn outline slot-open">Command slots</button>
            <span class="slot-quick-status" role="status" aria-live="polite"></span>
            <button type="button" class="action-btn outline slot-quick-stop" hidden>Stop</button>
        </div>`;
    const openButton = host.querySelector('.slot-open');
    const quickStatus = host.querySelector('.slot-quick-status');
    const quickStop = host.querySelector('.slot-quick-stop');
    const panel = document.createElement('div');
    panel.className = 'app-content slot-window-content';
    panel.hidden = true;
    panel.innerHTML = `
        <div class="slot-panel">
            <div class="slot-panel-title"></div>
            <div class="slot-port-status port-status"></div>
            <div class="slot-toolbar">
                ${port === 'uart' ? '' : `<label>Save operation <select class="compact-select slot-operation">
                    <option value="write">Write</option><option value="read">Read</option>
                    <option value="writeread">Write then Read</option></select></label>`}
                <span>Click a saved slot to send. Edit to name or configure it.</span>
            </div>
            <div class="slot-list"></div>
            <div class="slot-editor"></div>
            <div class="slot-status"></div>
        </div>`;
    containerDOM.appendChild(panel);
    const list = panel.querySelector('.slot-list');
    const editor = panel.querySelector('.slot-editor');
    const status = panel.querySelector('.slot-status');
    const panelPortStatus = panel.querySelector('.slot-port-status');
    const operationInput = panel.querySelector('.slot-operation');
    editor.id = `slot-editor-${port}`;

    function updateQuickStatus() {
        const text = repeat
            ? `${repeat.stopped ? 'Stopping' : 'Repeating'} #${repeat.index + 1} · ${repeat.delay / 1000}s`
            : message;
        if (quickStatus.textContent !== text) quickStatus.textContent = text;
        quickStatus.title = quickStatus.textContent;
        quickStop.hidden = !repeat;
        quickStop.disabled = !!repeat && repeat.stopped;
        quickStop.textContent = repeat && repeat.stopped ? 'Stopping' : 'Stop';
        quickStop.setAttribute('aria-label', repeat ? `Stop repeating slot ${repeat.index + 1}` : 'Stop repeating slot');
    }

    function show(text) {
        if (disposed) return;
        message = text;
        status.textContent = text;
        updateQuickStatus();
    }

    try {
        const stored = localStorage.getItem(storageKey);
        if (stored !== null) {
            const parsed = JSON.parse(stored);
            if (!Array.isArray(parsed) || parsed.length !== slotCount) throw new Error('Invalid slot data');
            slots = parsed;
        }
    } catch (error) {
        show(`Could not load slots: ${error.message}`);
    }

    function persist(next) {
        try {
            localStorage.setItem(storageKey, JSON.stringify(next));
            slots = next;
            return true;
        } catch (error) {
            show(`Could not save slots: ${error.message}`);
            return false;
        }
    }

    function settings(command) {
        return {
            name: typeof command?.slotName === 'string' ? command.slotName : '',
            interval: command?.slotInterval === undefined ? 1 : command.slotInterval
        };
    }

    function validInterval(value) {
        return typeof value === 'number' && Number.isFinite(value) && value >= 0.1 && value <= 2147483;
    }

    function draftChanged() {
        if (editing === null) return false;
        const saved = settings(slots[editing]);
        return draft.name !== saved.name || draft.interval !== String(saved.interval);
    }

    function closeEditor() {
        if (draftChanged() && !confirm('Discard unsaved slot settings?')) return false;
        editing = null;
        draft = null;
        return true;
    }

    function updatePortStatus() {
        const owner = portLocks.owner(port);
        const reserved = !!owner && owner.kind === 'automation';
        portStatus.textContent = reserved
            ? `${port.toUpperCase()} is reserved by Automation. Stop that task before sending.`
            : '';
        panelPortStatus.textContent = portStatus.textContent;
        if (!disposed && automationReserved !== reserved) {
            automationReserved = reserved;
            render();
        }
    }
    window.addEventListener('pico-port-lock-change', updatePortStatus);

    function openSlotWindow() {
        if (slotWindow) {
            slotWindow.show();
            slotWindow.restore();
            slotWindow.focus();
            return;
        }
        const parent = getParentWindow();
        const gap = 8;
        const viewportWidth = window.innerWidth - 2;
        const viewportHeight = window.innerHeight - 2;
        const desiredWidth = Math.min(480, Math.max(1, viewportWidth - gap * 2));
        const right = parent ? viewportWidth - parent.x - parent.width - gap : 0;
        const left = parent ? parent.x - gap : 0;
        let width = desiredWidth;
        let x = Math.max(0, Math.min(viewportWidth - width, parent ? parent.x : gap));
        let height = Math.min(420, Math.max(1, viewportHeight - 38));
        let y = Math.max(30, Math.min(viewportHeight - height, parent ? parent.y : 30));
        if (right >= desiredWidth || (right >= 280 && right >= left)) {
            width = Math.min(desiredWidth, right);
            x = parent.x + parent.width + gap;
        } else if (left >= 280) {
            width = Math.min(desiredWidth, left);
            x = parent.x - width - gap;
        } else if (parent && viewportHeight - parent.y - parent.height - gap >= 250) {
            height = Math.min(height, viewportHeight - parent.y - parent.height - gap);
            y = parent.y + parent.height + gap;
        } else {
            x = Math.max(0, viewportWidth - width - gap);
            const log = containerDOM.querySelector('.terminal-display');
            const logBottom = log && log.getBoundingClientRect().bottom;
            const belowLog = viewportHeight - logBottom - gap;
            if (log && belowLog >= 160) {
                height = Math.min(height, belowLog);
                y = logBottom + gap;
            } else {
                height = Math.min(height, 200);
                y = Math.max(30, viewportHeight - height - gap);
            }
        }
        panel.hidden = false;
        slotWindow = new WinBox({
            title: `${port.toUpperCase()} Command Slots`,
            mount: panel,
            width, height, x, y,
            minwidth: Math.min(280, width),
            minheight: Math.min(160, height),
            top: 30,
            class: ['no-full', 'no-max', 'no-min'],
            background: '#333',
            onclose(force) {
                if (!force && !closeEditor()) return true;
                if (force) { editing = null; draft = null; }
                panel.hidden = true;
                slotWindow = null;
                render();
                return false;
            }
        });
    }
    openButton.addEventListener('click', openSlotWindow);
    quickStop.addEventListener('click', () => stopRepeat('Repeat stopped.'));

    function keepSlotWindowVisible() {
        if (!slotWindow) return;
        const width = Math.min(slotWindow.width, Math.max(280, window.innerWidth - 2));
        const height = Math.min(slotWindow.height, Math.max(160, window.innerHeight - 32));
        if (width !== slotWindow.width || height !== slotWindow.height) slotWindow.resize(width, height);
        const x = Math.max(0, Math.min(slotWindow.x, window.innerWidth - slotWindow.width - 2));
        const y = Math.max(30, Math.min(slotWindow.y, window.innerHeight - slotWindow.height - 2));
        if (x !== slotWindow.x || y !== slotWindow.y) slotWindow.move(x, y);
    }
    window.addEventListener('resize', keepSlotWindowVisible);

    function stopRepeat(text) {
        if (!repeat) return;
        repeat.stopped = true;
        clearTimeout(repeat.timer);
        if (repeat.inFlight) {
            show('Stopping; waiting for the current command to finish.');
            if (!disposed) render();
        } else {
            portLocks.release(repeat.owner);
            repeat = null;
            show(text);
            if (!disposed) render();
        }
    }

    async function repeatOnce(job) {
        if (job.stopped) return;
        job.inFlight = true;
        try {
            await send(job.command);
            if (!job.stopped) show(`Slot ${job.index + 1} sent; repeating every ${job.delay / 1000}s after completion.`);
        } catch (error) {
            job.stopped = true;
            job.error = `Slot ${job.index + 1} stopped: ${error.message}`;
        } finally {
            job.inFlight = false;
            if (job.stopped) {
                portLocks.release(job.owner);
                if (repeat === job) repeat = null;
                show(job.error || 'Repeat stopped.');
                if (!disposed) render();
            } else {
                job.timer = setTimeout(() => repeatOnce(job), job.delay);
            }
        }
    }

    function makeButton(text, label, action, className = '') {
        const button = document.createElement('button');
        button.type = 'button';
        button.className = `action-btn outline slot-button ${className}`;
        button.textContent = text;
        button.setAttribute('aria-label', label);
        button.addEventListener('click', action);
        return button;
    }

    function renderEditor() {
        editor.textContent = '';
        if (editing === null) return;
        const index = editing;
        const command = slots[index];
        const running = repeat && repeat.index === index;
        const heading = document.createElement('div');
        heading.className = 'slot-editor-heading';
        heading.textContent = `Slot ${index + 1}: ${isValid(command) ? summarize(command) : 'Invalid saved command'}`;
        heading.title = heading.textContent;
        editor.appendChild(heading);

        const fields = document.createElement('div');
        fields.className = 'slot-editor-fields';
        const nameLabel = document.createElement('label');
        nameLabel.textContent = 'Name';
        const nameInput = document.createElement('input');
        nameInput.className = 'cmd-input slot-name-input';
        nameInput.placeholder = 'Optional name';
        nameInput.maxLength = 60;
        nameInput.value = draft.name;
        nameInput.setAttribute('aria-label', `Name for slot ${index + 1}`);
        nameInput.addEventListener('input', () => { draft.name = nameInput.value; });
        nameLabel.appendChild(nameInput);
        const intervalLabel = document.createElement('label');
        intervalLabel.textContent = 'Repeat every';
        const intervalInput = document.createElement('input');
        intervalInput.className = 'cmd-input slot-interval';
        intervalInput.type = 'number';
        intervalInput.min = '0.1';
        intervalInput.max = '2147483';
        intervalInput.step = 'any';
        intervalInput.value = draft.interval;
        intervalInput.setAttribute('aria-label', `Repeat interval for slot ${index + 1} in seconds`);
        intervalInput.addEventListener('input', () => { draft.interval = intervalInput.value; });
        intervalLabel.append(intervalInput, document.createTextNode('s'));
        fields.append(nameLabel, intervalLabel);
        editor.appendChild(fields);

        const actions = document.createElement('div');
        actions.className = 'slot-editor-actions';
        const save = makeButton('Save settings', `Save settings for slot ${index + 1}`, () => {
            const seconds = Number(draft.interval);
            if (!draft.interval.trim() || !validInterval(seconds)) {
                show('Interval must be 0.1 to 2147483 seconds.');
                intervalInput.focus();
                return;
            }
            const next = slots.slice();
            next[index] = { ...command, slotName: draft.name.trim(), slotInterval: seconds };
            if (persist(next)) {
                editing = null;
                draft = null;
                show(`Slot ${index + 1} settings saved.`);
                render();
            }
        });
        save.disabled = !!running;
        actions.appendChild(save);
        const load = makeButton('Load into editor', `Load slot ${index + 1} into editor`, () => {
            if (!isValid(command)) return show(`Slot ${index + 1} has an invalid command.`);
            loadCommand(command);
            if (operationInput) operationInput.value = command.operation;
            show(`Slot ${index + 1} loaded into the tool inputs.`);
            const parent = getParentWindow();
            if (parent) { parent.show(); parent.restore(); parent.focus(); }
        });
        load.disabled = !isValid(command);
        actions.appendChild(load);
        const replace = makeButton('Replace command', `Replace command in slot ${index + 1}`, () => {
            const current = getCurrent(operationInput ? operationInput.value : 'write');
            if (!current) return show('Check the tool inputs before replacing this command.');
            if (!confirm(`Replace the command in slot ${index + 1} with the current tool inputs?`)) return;
            const next = slots.slice();
            next[index] = { ...current, slotName: command.slotName, slotInterval: command.slotInterval };
            if (persist(next)) { show(`Slot ${index + 1} command replaced.`); render(); }
        });
        replace.disabled = !!running;
        actions.appendChild(replace);
        const clear = makeButton('Clear', `Clear slot ${index + 1}`, () => {
            if (!confirm(`Clear slot ${index + 1}?`)) return;
            const next = slots.slice();
            next[index] = null;
            if (persist(next)) {
                editing = null;
                draft = null;
                show(`Slot ${index + 1} cleared.`);
                render();
            }
        });
        clear.disabled = !!running;
        actions.appendChild(clear);
        actions.appendChild(makeButton('Close', `Close editor for slot ${index + 1}`, () => {
            if (closeEditor()) render();
        }));
        editor.appendChild(actions);
        if (running) {
            const hint = document.createElement('div');
            hint.className = 'slot-editor-hint';
            hint.textContent = 'Stop this slot before changing or clearing it.';
            editor.appendChild(hint);
        }
    }

    function render() {
        const focused = panel.contains(document.activeElement) ? document.activeElement : null;
        const focusedLabel = focused?.getAttribute('aria-label');
        const selection = focused?.type === 'text' ? [focused.selectionStart, focused.selectionEnd] : null;
        const used = slots.filter(command => command !== null).length;
        panel.querySelector('.slot-panel-title').textContent = repeat
            ? `Command slots · ${repeat.stopped ? 'stopping' : 'repeating'} #${repeat.index + 1}`
            : `Command slots · ${used}/${slotCount}`;
        updateQuickStatus();
        const owner = portLocks.owner(port);
        const reserved = owner && owner.kind === 'automation';
        list.textContent = '';
        slots.forEach((command, index) => {
            const row = document.createElement('div');
            const running = repeat && repeat.index === index;
            row.className = `slot-row${running ? ' slot-running' : ''}`;
            if (command === null) {
                const save = makeButton(`+ Save #${index + 1}`, `Save current command to slot ${index + 1}`, () => {
                    const current = getCurrent(operationInput ? operationInput.value : 'write');
                    if (!current) return show('Check the tool inputs before saving.');
                    const next = slots.slice();
                    next[index] = { ...current, slotName: '', slotInterval: 1 };
                    if (persist(next)) { show(`Slot ${index + 1} saved. Use Edit to name it or set its interval.`); render(); }
                }, 'slot-empty');
                row.appendChild(save);
            } else {
                const valid = isValid(command);
                const meta = settings(command);
                const description = valid ? summarize(command) : 'Invalid saved command';
                const title = meta.name || (valid ? preview(command) : description);
                const sendButton = makeButton(`#${index + 1} ${title}`, `Send slot ${index + 1}: ${title}`, async () => {
                    try {
                        await withPortLock(port, `${port.toUpperCase()} slot ${index + 1}`, () => send(command));
                        show(`Slot ${index + 1} sent.`);
                    } catch (error) {
                        show(error.message);
                    }
                }, 'slot-send');
                sendButton.title = `Send: ${description}`;
                sendButton.disabled = !valid || !!reserved || !!repeat;
                row.appendChild(sendButton);
                const repeatButton = makeButton(running ? (repeat.stopped ? 'Stopping' : 'Stop') : 'Repeat',
                    `${running ? 'Stop repeating' : 'Repeat'} slot ${index + 1}`, () => {
                        if (running) return stopRepeat('Repeat stopped.');
                        if (!validInterval(meta.interval)) return show(`Edit slot ${index + 1} to set a valid interval.`);
                        const owner = { label: `${port.toUpperCase()} repeating slot ${index + 1}` };
                        const conflict = portLocks.acquire([port], owner);
                        if (conflict) return show(portConflictMessage(conflict));
                        repeat = { owner, index, command: { ...command }, delay: Math.round(meta.interval * 1000), stopped: false, inFlight: false };
                        render();
                        repeatOnce(repeat);
                    }, running ? 'slot-stop' : 'slot-repeat');
                repeatButton.disabled = running ? repeat.stopped : !valid || !!reserved || !!repeat;
                repeatButton.title = validInterval(meta.interval) ? `Repeat every ${meta.interval}s after completion` : 'Set a valid interval in Edit';
                row.appendChild(repeatButton);
                const editButton = makeButton('Edit', `Edit slot ${index + 1}`, () => {
                    if (editing === index) {
                        if (closeEditor()) render();
                        return;
                    }
                    if (!closeEditor()) return;
                    editing = index;
                    draft = { name: meta.name, interval: String(meta.interval) };
                    render();
                    const input = Array.from(panel.querySelectorAll('[aria-label]')).find(element =>
                        element.getAttribute('aria-label') === `Name for slot ${index + 1}`);
                    if (input) input.focus({ preventScroll: true });
                    editor.scrollIntoView({ block: 'nearest' });
                }, 'slot-edit');
                editButton.setAttribute('aria-controls', editor.id);
                editButton.setAttribute('aria-expanded', String(editing === index));
                row.appendChild(editButton);
            }
            list.appendChild(row);
        });
        renderEditor();
        if (focusedLabel) {
            let label = focusedLabel;
            if (repeat && focusedLabel === `Repeat slot ${repeat.index + 1}`) {
                label = `Stop repeating slot ${repeat.index + 1}`;
            } else if (!repeat && focusedLabel.startsWith('Stop repeating slot ')) {
                label = focusedLabel.replace('Stop repeating', 'Repeat');
            }
            const candidates = Array.from(panel.querySelectorAll('[aria-label]'));
            let target = candidates.find(element =>
                element.getAttribute('aria-label') === label && !element.disabled);
            const saved = focusedLabel.match(/^Save current command to slot (\d+)$/);
            if (!target && saved) target = candidates.find(element =>
                element.getAttribute('aria-label').startsWith(`Send slot ${saved[1]}:`) && !element.disabled);
            if (target) {
                target.focus({ preventScroll: true });
                if (selection && target.type === 'text') target.setSelectionRange(...selection);
            }
        }
    }
    updatePortStatus();

    return {
        beforeClose() {
            return !draftChanged() || confirm('Close this tool and discard unsaved slot settings?');
        },
        dispose() {
            disposed = true;
            stopRepeat('Repeat stopped.');
            if (slotWindow) slotWindow.close(true);
            window.removeEventListener('pico-port-lock-change', updatePortStatus);
            window.removeEventListener('resize', keepSlotWindowVisible);
        }
    };
}
