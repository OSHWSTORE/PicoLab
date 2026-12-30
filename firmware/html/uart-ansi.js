const UART_ANSI_COLORS = [
    '#000000', '#cd3131', '#0dbc79', '#e5e510', '#2472c8', '#bc3fbc', '#11a8cd', '#e5e5e5',
    '#666666', '#f14c4c', '#23d18b', '#f5f543', '#3b8eea', '#d670d6', '#29b8db', '#ffffff'
];

function uartAnsiIndexedColor(index) {
    if (index < 16) return UART_ANSI_COLORS[index];
    if (index < 232) {
        const n = index - 16;
        const levels = [0, 95, 135, 175, 215, 255];
        return `rgb(${levels[Math.floor(n / 36)]}, ${levels[Math.floor(n / 6) % 6]}, ${levels[n % 6]})`;
    }
    const level = 8 + (index - 232) * 10;
    return `rgb(${level}, ${level}, ${level})`;
}

function createUartAnsiParser() {
    let mode = 'text';
    let sequence = '';
    let style = {};

    function sgr(parameters) {
        const values = parameters === '' ? [0] : parameters.split(';').map(value => value === '' ? 0 : Number(value));
        if (values.some(value => !Number.isInteger(value) || value < 0)) return;
        for (let i = 0; i < values.length; i++) {
            const value = values[i];
            if (value === 0) style = {};
            else if (value === 1) style.bold = true;
            else if (value === 22) delete style.bold;
            else if (value === 4) style.underline = true;
            else if (value === 24) delete style.underline;
            else if (value === 7) style.inverse = true;
            else if (value === 27) delete style.inverse;
            else if (value === 39) delete style.color;
            else if (value === 49) delete style.backgroundColor;
            else if ((value >= 30 && value <= 37) || (value >= 90 && value <= 97))
                style.color = UART_ANSI_COLORS[value < 90 ? value - 30 : value - 90 + 8];
            else if ((value >= 40 && value <= 47) || (value >= 100 && value <= 107))
                style.backgroundColor = UART_ANSI_COLORS[value < 100 ? value - 40 : value - 100 + 8];
            else if (value === 38 || value === 48) {
                const key = value === 38 ? 'color' : 'backgroundColor';
                if (values[i + 1] === 5 && values[i + 2] <= 255) {
                    style[key] = uartAnsiIndexedColor(values[i + 2]);
                    i += 2;
                } else if (values[i + 1] === 2 && values.slice(i + 2, i + 5).length === 3 &&
                           values.slice(i + 2, i + 5).every(channel => channel <= 255)) {
                    style[key] = `rgb(${values.slice(i + 2, i + 5).join(', ')})`;
                    i += 4;
                } else {
                    break;
                }
            }
        }
    }

    function write(input) {
        const segments = [];
        let text = '';
        function flush() {
            if (text) segments.push({ text, style: { ...style } });
            text = '';
        }
        for (const char of input) {
            if (mode === 'text') {
                if (char === '\x1b') { flush(); mode = 'escape'; }
                else if (char === '\n' || char === '\t' || char >= ' ') text += char;
            } else if (mode === 'escape') {
                if (char === '[') { mode = 'csi'; sequence = ''; }
                else if (char === ']') mode = 'osc';
                else mode = 'text';
            } else if (mode === 'csi') {
                if (char >= '@' && char <= '~') {
                    if (char === 'm') sgr(sequence);
                    mode = 'text';
                } else if (sequence.length < 128) sequence += char;
                else mode = 'text';
            } else if (mode === 'osc') {
                if (char === '\x07') mode = 'text';
                else if (char === '\x1b') mode = 'osc-escape';
            } else if (mode === 'osc-escape') {
                mode = char === '\\' ? 'text' : 'osc';
            }
        }
        flush();
        return segments;
    }

    return { write, reset() { mode = 'text'; sequence = ''; style = {}; } };
}
