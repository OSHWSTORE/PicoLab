const portLocks = (() => {
    const owners = new Map();
    const validPorts = new Set(['uart', 'i2c', 'spi', 'gpio', 'power']);

    function acquire(ports, owner) {
        for (const port of ports) {
            if (!validPorts.has(port)) throw new Error(`Unknown interface: ${port}`);
            const holder = owners.get(port);
            if (holder && holder !== owner) return { port, owner: holder };
        }
        for (const port of ports) owners.set(port, owner);
        window.dispatchEvent(new Event('pico-port-lock-change'));
        return null;
    }

    function release(owner) {
        let changed = false;
        for (const [port, holder] of owners) {
            if (holder === owner) {
                owners.delete(port);
                changed = true;
            }
        }
        if (changed) window.dispatchEvent(new Event('pico-port-lock-change'));
    }

    return { acquire, release, owner: port => owners.get(port) };
})();

function portConflictMessage(conflict) {
    return `${conflict.port.toUpperCase()} is in use by ${conflict.owner.label}.`;
}

async function withPortLock(port, label, action) {
    const owner = { label };
    const conflict = portLocks.acquire([port], owner);
    if (conflict) throw new Error(portConflictMessage(conflict));
    try {
        return await action();
    } finally {
        portLocks.release(owner);
    }
}
