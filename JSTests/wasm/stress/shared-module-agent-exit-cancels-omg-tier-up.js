//@ skip unless $isOMGPlatform
//@ runDefaultWasm("--numberOfWasmCompilerThreads=1")

// As shared-module-agent-exit-cancels-tier-up.js, for the compiles that BBQ code asks for: the agent ends while its
// OMG compiles wait for the one compiler thread.

// A build with assertions compiles some hundred times slower: fewer functions keep the one compiler thread busy.
const functionCount = $vm.assertEnabled() ? 40 : 160;
const additions = 1500;
const hot = 200000;
const attempts = 10;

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

// Functions that are slow to compile: a loop of as many turns as the argument says, then 1500 additions.
//   (func (param i32) (result i32) (local i32)
//     (loop (br_if 0 (i32.lt_u (local.tee 1 (i32.add (local.get 1) (i32.const 1))) (local.get 0))))
//     (local.set 1 (i32.add (local.get 1) (i32.const 1))) ... 1500 times
//     (local.get 1))
// Each attempt has a module of its own: `attempt` is in a custom section.
function makeModuleBytes(attempt) {
    const head = [1, 1, 0x7f, 0x03, 0x40, 0x20, 1, 0x41, 1, 0x6a, 0x22, 1, 0x20, 0, 0x49, 0x0d, 0, 0x0b];
    const body = new Uint8Array(head.length + additions * 7 + 3);
    body.set(head);
    for (let i = 0; i < additions; ++i)
        body.set([0x20, 1, 0x41, 1, 0x6a, 0x21, 1], head.length + i * 7);
    body.set([0x20, 1, 0x0b], head.length + additions * 7);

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
    const start = [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...section(0, [1, 0x61, attempt]), ...section(1, [1, 0x60, 1, 0x7f, 1, 0x7f]), ...section(3, functions), ...section(7, exports), 10, ...encodeULEB(code.length)];
    const bytes = new Uint8Array(start.length + code.length);
    bytes.set(start);
    bytes.set(code, start.length);
    return bytes;
}

function waitUntil(condition, what) {
    const deadline = Date.now() + 120000;
    while (!condition()) {
        if (Date.now() > deadline)
            throw new Error(what);
        $262.agent.sleep(1);
    }
}

// Returns whether a compile of the agent was cancelled, and so whether the attempt has shown anything.
function attempt(number) {
    $262.agent.start(`
        $262.agent.receiveBroadcast(module => {
            const { exports } = new WebAssembly.Instance(module);
            const inFlight = () => $vm.wasmModuleTierUpsInFlight(module);
            // Every function gets its BBQ code first.
            for (let i = 0; i < ${functionCount}; ++i)
                exports["f" + i](300);
            while (inFlight()[0])
                $262.agent.sleep(1);
            // Then each asks for more, faster than one compiler thread gives it.
            for (let i = 0; i < ${functionCount}; ++i)
                exports["f" + i](${hot});
            $262.agent.report(JSON.stringify(inFlight()));
            $262.agent.leaving();
        });
    `);

    const module = new WebAssembly.Module(makeModuleBytes(number));
    const { exports } = new WebAssembly.Instance(module);
    const numberWithOMG = () => {
        let result = 0;
        for (let i = 0; i < functionCount; ++i)
            result += $vm.wasmCalleeIDs(exports["f" + i])[1] !== 0;
        return result;
    };
    const inFlight = () => $vm.wasmModuleTierUpsInFlight(module).reduce((a, b) => a + b);

    $262.agent.broadcast(module);
    let report;
    while ((report = $262.agent.getReport()) === null)
        $262.agent.sleep(1);

    // The agent's VM is destroyed some time after its report. The compile that was running then finishes on its
    // own. A function that still waits after that waits for a compile that nobody will do.
    waitUntil(() => !inFlight(), "functions wait for a compile that was cancelled");
    if (numberWithOMG() === functionCount)
        return false;

    // This thread asks for the ones that were cancelled, and gets them.
    waitUntil(() => {
        for (let i = 0; i < functionCount; ++i) {
            if (exports["f" + i](hot) !== hot + additions)
                throw new Error("bad result");
        }
        waitUntil(() => !inFlight(), "functions wait for a compile of this thread");
        return numberWithOMG() === functionCount;
    }, "not every function got its OMG code");
    return true;
}

let cancelled = false;
for (let number = 0; number < attempts && !cancelled; ++number)
    cancelled = attempt(number);
if (!cancelled)
    throw new Error("no compile was cancelled in " + attempts + " attempts");
