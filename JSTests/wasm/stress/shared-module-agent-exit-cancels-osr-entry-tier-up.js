//@ skip unless $isOMGPlatform
//@ runDefaultWasm("--numberOfWasmCompilerThreads=1")

// As shared-module-agent-exit-cancels-tier-up.js, for the compile that a loop in BBQ code asks for when the
// function already has its OMG code: the OMG code of that loop, to enter in the middle. This thread is in the same
// loop, in BBQ code, while the agent asks, ends, and has its compile cancelled. Then this loop asks again.

function encodeULEB(value) {
    const result = [];
    do {
        let byte = value & 0x7f;
        value >>>= 7;
        if (value)
            byte |= 0x80;
        result.push(byte);
    } while (value);
    return result;
}

function section(id, payload) {
    return [id, ...encodeULEB(payload.length), ...payload];
}

// Many functions that are quick to ask for their BBQ compile and slow to compile. They keep the one compiler thread
// busy: a loop of 300 turns, then 2500 additions.
function makeBusyBytes(functionCount) {
    const additions = 2500;
    const body = new Uint8Array(19 + additions * 7 + 3);
    body.set([1, 1, 0x7f, 0x03, 0x40, 0x20, 0, 0x41, 1, 0x6a, 0x22, 0, 0x41, 0xac, 0x02, 0x49, 0x0d, 0, 0x0b]);
    for (let i = 0; i < additions; ++i)
        body.set([0x20, 0, 0x41, 1, 0x6a, 0x21, 0], 19 + i * 7);
    body.set([0x20, 0, 0x0b], 19 + additions * 7);
    const functions = [...encodeULEB(functionCount)];
    const exports = [...encodeULEB(functionCount)];
    for (let i = 0; i < functionCount; ++i) {
        const name = [..."f" + i].map(character => character.charCodeAt(0));
        functions.push(0);
        exports.push(name.length, ...name, 0, ...encodeULEB(i));
    }
    const entry = [...encodeULEB(body.length), ...body];
    const code = new Uint8Array(encodeULEB(functionCount).length + functionCount * entry.length);
    code.set(encodeULEB(functionCount));
    for (let i = 0; i < functionCount; ++i)
        code.set(entry, code.length - (functionCount - i) * entry.length);
    const start = [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...section(1, [1, 0x60, 0, 1, 0x7f]), ...section(3, functions), ...section(7, exports), 10, ...encodeULEB(code.length)];
    const bytes = new Uint8Array(start.length + code.length);
    bytes.set(start);
    bytes.set(code, start.length);
    return bytes;
}

// (import "e" "tick" (func (result i32)))
// (func (export "f") (loop (br_if 0 (call 0))))
const loopBytes = new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, [2, 0x60, 0, 1, 0x7f, 0x60, 0, 0]),
    ...section(2, [1, 1, 0x65, 4, 0x74, 0x69, 0x63, 0x6b, 0, 0]),
    ...section(3, [1, 1]),
    ...section(7, [1, 1, 0x66, 0, 1]),
    ...section(10, [1, 9, 0, 0x03, 0x40, 0x10, 0, 0x0d, 0, 0x0b, 0x0b])]);

const busyCount = 150;
const tickLimit = 4000000;

$262.agent.start(`
    ${encodeULEB.toString()}
    ${section.toString()}
    ${makeBusyBytes.toString()}
    $262.agent.receiveBroadcast(module => {
        const busy = new WebAssembly.Instance(new WebAssembly.Module(makeBusyBytes(${busyCount}))).exports;
        let isBusy = false, ticks = 0, ticksWhenBusy = 0, instance;
        const tick = () => {
            ++ticks;
            if (!isBusy) {
                if (ticks > ${tickLimit})
                    return 0;
                if (!(ticks & 255) && $vm.wasmCalleeIDs(instance.exports.f)[1] !== 0) {
                    // f has its OMG code, and this loop is still in BBQ code.
                    for (let i = 0; i < ${busyCount}; ++i)
                        busy["f" + i]();
                    isBusy = true;
                    ticksWhenBusy = ticks;
                }
                return 1;
            }
            // The loop goes on until it has asked for its OSR entry compile.
            return !$vm.wasmModuleTierUpsInFlight(module)[2] && ticks - ticksWhenBusy < ${tickLimit};
        };
        instance = new WebAssembly.Instance(module, { e: { tick } });
        instance.exports.f();
        $262.agent.report(JSON.stringify($vm.wasmModuleTierUpsInFlight(module)));
        $262.agent.leaving();
    });
`);

const module = new WebAssembly.Module(loopBytes);
const inFlight = () => $vm.wasmModuleTierUpsInFlight(module);
const waitUntil = (condition, what) => {
    const deadline = Date.now() + 60000;
    while (!condition()) {
        if (Date.now() > deadline)
            throw new Error(what);
        $262.agent.sleep(1);
    }
};

let state = "to BBQ", ticks = 0, ticksAtState = 0, instance;
const tick = () => {
    ++ticks;
    switch (state) {
    case "to BBQ":
        if (ticks > tickLimit)
            throw new Error("the loop did not get BBQ code");
        if ($vm.wasmCalleeIDs(instance.exports.f)[0] !== 0) {
            state = "in BBQ";
            ticksAtState = ticks;
        }
        return 1;
    case "in BBQ": {
        if (ticks - ticksAtState < 2000)
            return 1;
        // This loop is in BBQ code now. It stays there while the agent runs and ends.
        $262.agent.broadcast(module);
        let report;
        while ((report = $262.agent.getReport()) === null)
            $262.agent.sleep(1);
        if (JSON.parse(report)[2] !== 1)
            throw new Error("the agent was to end with the OSR entry compile pending, but had " + report);
        waitUntil(() => !inFlight()[2], "the loop waits for a compile that was cancelled");
        state = "asks again";
        ticksAtState = ticks;
        return 1;
    }
    case "asks again":
        if (ticks - ticksAtState > tickLimit)
            throw new Error("the loop did not ask for its OSR entry compile again");
        if (!inFlight()[2])
            return 1;
        waitUntil(() => !inFlight()[2], "the loop waits for its own compile");
        return 0;
    }
    throw new Error("unreachable");
};
instance = new WebAssembly.Instance(module, { e: { tick } });
instance.exports.f();
