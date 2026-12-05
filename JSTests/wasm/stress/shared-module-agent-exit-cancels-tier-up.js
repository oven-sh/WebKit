//@ runDefaultWasm("--numberOfWasmCompilerThreads=1")

// A module can run in two agents. A function asks for its compile in the next tier once, and nobody asks again
// while that compile is pending. The compiles an agent asked for are cancelled when the agent ends: the functions
// whose compile never started must go back to asking.

const functionCount = 100;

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

// Functions that are quick to ask for their compile and slow to compile: a loop of 300 turns, then 2500 additions.
//   (func (result i32) (local i32)
//     (loop (br_if 0 (i32.lt_u (local.tee 0 (i32.add (local.get 0) (i32.const 1))) (i32.const 300))))
//     (local.set 0 (i32.add (local.get 0) (i32.const 1))) ... 2500 times
//     (local.get 0))
function makeModuleBytes(functionCount) {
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

$262.agent.start(`
    $262.agent.receiveBroadcast(module => {
        const { exports } = new WebAssembly.Instance(module);
        // One compiler thread does not keep up.
        for (let i = 0; i < ${functionCount}; ++i)
            exports["f" + i]();
        $262.agent.report(String($vm.wasmModuleTierUpsInFlight(module)[0]));
        $262.agent.leaving();
    });
`);

const module = new WebAssembly.Module(makeModuleBytes(functionCount));
const { exports } = new WebAssembly.Instance(module);
const numberWithBBQ = () => {
    let result = 0;
    for (let i = 0; i < functionCount; ++i)
        result += $vm.wasmCalleeIDs(exports["f" + i])[0] !== 0;
    return result;
};
const inFlight = () => $vm.wasmModuleTierUpsInFlight(module).reduce((a, b) => a + b);
const waitUntil = (condition, what) => {
    const deadline = Date.now() + 60000;
    while (!condition()) {
        if (Date.now() > deadline)
            throw new Error(what);
        $262.agent.sleep(1);
    }
};

$262.agent.broadcast(module);
let report;
while ((report = $262.agent.getReport()) === null)
    $262.agent.sleep(1);
if (!(Number(report) > 0))
    throw new Error("the agent was to end with compiles pending, but had " + report);

// The agent's VM is destroyed some time after its report. The compile that was running then finishes on its own.
waitUntil(() => !inFlight(), "functions wait for a compile that was cancelled");
const compiledForAgent = numberWithBBQ();
if (compiledForAgent >= functionCount)
    throw new Error("no compile was cancelled");

// This thread asks for the ones that were cancelled, and gets them.
for (let i = 0; i < functionCount; ++i) {
    if (exports["f" + i]() !== 2800)
        throw new Error("bad result");
}
waitUntil(() => !inFlight(), "functions wait for a compile of this thread");
if (numberWithBBQ() !== functionCount)
    throw new Error(numberWithBBQ() + " of " + functionCount + " functions were compiled, " + compiledForAgent + " of them for the agent");
