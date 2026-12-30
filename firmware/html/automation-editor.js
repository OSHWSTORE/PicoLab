const AUTOMATION_COLOR_PALETTE = Object.freeze([
    '#ffffff', '#c7c7cc', '#8e8e93', '#48484a', '#1c1c1e', '#000000',
    '#ff3b30', '#ff9500', '#ffcc00', '#34c759', '#30d5c8', '#007aff',
    '#af52de', '#ff2d55', '#a2845e', '#ff6482', '#64d2ff', '#bf5af2'
]);

function findAutomationColors(source, supports) {
    const matches = [];
    const pattern = /#[0-9a-f]{3,8}(?![\w-])|\b(?:rgba?|hsla?)\([^()\r\n]*\)/gi;
    for (const match of source.matchAll(pattern)) {
        const value = match[0];
        if (value[0] === '#' && ![4, 5, 7, 9].includes(value.length)) continue;
        if (supports(value)) matches.push({ from: match.index, value });
    }
    return matches;
}

function automationColorReplacement(original, selected) {
    if (original[0] === '#') {
        const alpha = original.length === 5 ? original[4].repeat(2) :
            original.length === 9 ? original.slice(7) : '';
        return selected + alpha;
    }
    const args = original.slice(original.indexOf('(') + 1, -1);
    const parts = args.split(',');
    const alpha = args.includes('/') ? args.slice(args.lastIndexOf('/') + 1).trim() :
        parts.length === 4 ? parts[3].trim() : '';
    if (!alpha) return selected;
    const rgb = [1, 3, 5].map(index => parseInt(selected.slice(index, index + 2), 16));
    return `rgb(${rgb.join(' ')} / ${alpha})`;
}

function initAutomationEditor(textarea, onChange, onError) {
    const cm = CodeMirror.fromTextArea(textarea, {
        mode: 'javascript',
        lineWrapping: true,
        viewportMargin: 20
    });
    const wrapper = cm.getWrapperElement();
    cm.getInputField().setAttribute('aria-label', 'Automation JavaScript');
    const canvas = document.createElement('canvas');
    const context = canvas.getContext('2d');
    const markers = [];
    let timer = null;
    let disposed = false;
    let picking = false;
    let dirty = false;
    let disabled = false;
    let palette = null;

    function rgbHex(value) {
        context.fillStyle = '#000000';
        context.fillStyle = value;
        const normalized = context.fillStyle;
        if (/^#[0-9a-f]{6}$/i.test(normalized)) return normalized;
        const match = normalized.match(/^rgba?\(\s*(\d+),\s*(\d+),\s*(\d+)/i);
        if (!match) throw new Error(`Could not display color ${value}`);
        return '#' + match.slice(1).map(part => Number(part).toString(16).padStart(2, '0')).join('');
    }

    function closePalette(focusEditor = false) {
        if (!palette) return;
        const { panel, swatch, preview, color } = palette;
        palette = null;
        picking = false;
        swatch.setAttribute('aria-expanded', 'false');
        preview.style.backgroundColor = color.value;
        panel.remove();
        document.removeEventListener('pointerdown', onOutsidePointer, true);
        document.removeEventListener('keydown', onPaletteKey, true);
        window.removeEventListener('resize', onPaletteResize);
        if (dirty) scheduleRender();
        if (focusEditor && !disposed && !disabled) cm.focus();
    }

    function onOutsidePointer(event) {
        if (palette && !palette.panel.contains(event.target) && !palette.swatch.contains(event.target)) {
            closePalette();
        }
    }

    function onPaletteKey(event) {
        if (event.key !== 'Escape') return;
        event.preventDefault();
        event.stopPropagation();
        closePalette(true);
    }

    function onPaletteResize() { closePalette(); }

    function applyColor(selected) {
        if (!palette) return;
        const { color, marker } = palette;
        if (disabled) {
            onError('Stop automation before changing colors');
            closePalette();
            return;
        }
        const start = marker.find();
        const end = start && cm.posFromIndex(cm.indexFromPos(start) + color.value.length);
        if (!start || cm.getRange(start, end) !== color.value) {
            onError('Color changed while the picker was open; select it again');
            closePalette();
            return;
        }
        closePalette();
        cm.replaceRange(automationColorReplacement(color.value, selected), start, end, 'color');
        cm.focus();
    }

    function openPalette(swatch, preview, color, marker, initial) {
        if (palette && palette.swatch === swatch) {
            closePalette(true);
            return;
        }
        closePalette();
        if (disabled) return;
        const panel = document.createElement('div');
        panel.className = 'automation-color-palette';
        panel.setAttribute('role', 'dialog');
        panel.setAttribute('aria-label', 'Color palette');
        const heading = document.createElement('div');
        heading.className = 'automation-color-palette-heading';
        heading.textContent = 'Colors';
        panel.appendChild(heading);
        const grid = document.createElement('div');
        grid.className = 'automation-color-palette-grid';
        for (const value of AUTOMATION_COLOR_PALETTE) {
            const button = document.createElement('button');
            button.type = 'button';
            button.className = 'automation-color-preset';
            button.style.backgroundColor = value;
            button.setAttribute('aria-label', `Choose color ${value}`);
            button.setAttribute('aria-pressed', String(value === initial));
            button.title = value;
            button.addEventListener('click', () => applyColor(value));
            grid.appendChild(button);
        }
        panel.appendChild(grid);
        const custom = document.createElement('div');
        custom.className = 'automation-color-custom';
        const customHeading = document.createElement('div');
        customHeading.textContent = 'Custom color';
        custom.appendChild(customHeading);
        const sliders = [];
        const hex = document.createElement('input');
        const sample = document.createElement('span');
        const error = document.createElement('div');
        sample.className = 'automation-custom-preview';
        hex.type = 'text';
        hex.value = initial;
        hex.maxLength = 7;
        hex.spellcheck = false;
        hex.setAttribute('aria-label', 'Custom hex color');
        error.className = 'automation-color-error';
        error.setAttribute('role', 'status');
        function setCustom(value) {
            hex.value = value.toLowerCase();
            sample.style.backgroundColor = value;
            sliders.forEach((slider, index) => {
                slider.value = parseInt(value.slice(1 + index * 2, 3 + index * 2), 16);
            });
            error.textContent = '';
        }
        for (const channel of ['R', 'G', 'B']) {
            const label = document.createElement('label');
            label.className = 'automation-color-channel';
            const name = document.createElement('span');
            name.textContent = channel;
            const slider = document.createElement('input');
            slider.type = 'range';
            slider.min = '0';
            slider.max = '255';
            slider.setAttribute('aria-label', `${channel} channel`);
            slider.addEventListener('input', () => {
                const value = '#' + sliders.map(item => Number(item.value).toString(16).padStart(2, '0')).join('');
                hex.value = value;
                sample.style.backgroundColor = value;
                error.textContent = '';
            });
            sliders.push(slider);
            label.appendChild(name);
            label.appendChild(slider);
            custom.appendChild(label);
        }
        const row = document.createElement('div');
        row.className = 'automation-color-custom-row';
        const apply = document.createElement('button');
        apply.type = 'button';
        apply.textContent = 'Apply';
        apply.addEventListener('click', () => {
            if (!/^#[0-9a-f]{6}$/i.test(hex.value)) {
                error.textContent = 'Enter a color as #RRGGBB';
                return;
            }
            applyColor(hex.value.toLowerCase());
        });
        hex.addEventListener('input', () => {
            if (/^#[0-9a-f]{6}$/i.test(hex.value)) setCustom(hex.value);
        });
        hex.addEventListener('keydown', event => {
            if (event.key === 'Enter') { event.preventDefault(); apply.click(); }
        });
        row.appendChild(sample);
        row.appendChild(hex);
        row.appendChild(apply);
        custom.appendChild(row);
        custom.appendChild(error);
        setCustom(initial);
        panel.appendChild(custom);
        panel.style.visibility = 'hidden';
        document.body.appendChild(panel);
        const anchor = swatch.getBoundingClientRect();
        const bounds = panel.getBoundingClientRect();
        const left = Math.max(8, Math.min(anchor.left, window.innerWidth - bounds.width - 8));
        const below = anchor.bottom + 6;
        const top = below + bounds.height <= window.innerHeight - 8
            ? below : Math.max(8, anchor.top - bounds.height - 6);
        panel.style.left = `${left}px`;
        panel.style.top = `${top}px`;
        panel.style.visibility = '';
        palette = { panel, swatch, preview, color, marker };
        picking = true;
        swatch.setAttribute('aria-expanded', 'true');
        document.addEventListener('pointerdown', onOutsidePointer, true);
        document.addEventListener('keydown', onPaletteKey, true);
        window.addEventListener('resize', onPaletteResize);
        grid.querySelector('button').focus();
    }

    function render() {
        if (disposed || picking) return;
        dirty = false;
        cm.operation(() => {
            for (const marker of markers) marker.clear();
            markers.length = 0;
            const colors = findAutomationColors(cm.getValue(), value => CSS.supports('color', value));
            for (const color of colors) {
                const tokenType = cm.getTokenTypeAt(cm.posFromIndex(color.from + 1)) || '';
                if (!/(?:^|\s)(?:string(?:-2)?|comment)(?:\s|$)/.test(tokenType)) continue;
                const swatch = document.createElement('button');
                swatch.type = 'button';
                swatch.className = 'automation-color-swatch';
                const preview = document.createElement('span');
                preview.className = 'automation-color-preview';
                preview.style.backgroundColor = color.value;
                swatch.setAttribute('aria-label', `Choose color for ${color.value}`);
                swatch.setAttribute('aria-haspopup', 'dialog');
                swatch.setAttribute('aria-expanded', 'false');
                swatch.title = `Choose color for ${color.value}`;
                swatch.disabled = disabled;
                let initial;
                try {
                    initial = rgbHex(color.value);
                } catch (error) {
                    onError(error.message);
                    continue;
                }
                swatch.appendChild(preview);
                const marker = cm.setBookmark(cm.posFromIndex(color.from), {
                    widget: swatch, insertLeft: true
                });
                markers.push(marker);
                swatch.addEventListener('click', () => openPalette(swatch, preview, color, marker, initial));
            }
        });
    }

    function scheduleRender() {
        if (disposed) return;
        dirty = true;
        clearTimeout(timer);
        timer = setTimeout(render, 80);
    }
    cm.on('change', () => {
        onChange();
        scheduleRender();
    });
    cm.on('scroll', () => closePalette());
    const resizeObserver = new ResizeObserver(() => cm.refresh());
    resizeObserver.observe(wrapper);
    requestAnimationFrame(() => { if (!disposed) cm.refresh(); });
    scheduleRender();
    return {
        getValue: () => cm.getValue(),
        setValue: value => cm.setValue(value),
        insertText: value => cm.replaceSelection(value, 'end', '+input'),
        focus: () => cm.focus(),
        setDisabled(value) {
            disabled = value;
            if (value) closePalette();
            cm.setOption('readOnly', value ? 'nocursor' : false);
            wrapper.classList.toggle('automation-editor-disabled', value);
            wrapper.querySelectorAll('.automation-color-swatch').forEach(button => { button.disabled = value; });
        },
        dispose() {
            disposed = true;
            clearTimeout(timer);
            closePalette();
            resizeObserver.disconnect();
            cm.toTextArea();
        }
    };
}
