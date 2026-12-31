//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

// WebAssembly code that runs for as long as we like holds up neither a collection nor a detach.
const module = new WebAssembly.Module(wasmBytes.shared);
const memory = new WebAssembly.Memory({ initial: 1, maximum: 64, shared: true });
const cells = new Int32Array(memory.buffer);
const [isDone, isRunning] = [0, 1];

function start(name) {
    cells.fill(0);
    const thread = new Thread(() => new WebAssembly.Instance(module, { env: { memory } }).exports[name]({ value: [name] }).value[0]);
    while (!Atomics.load(cells, isRunning))
        Atomics.wait(cells, isRunning, 0, 1);
    return thread;
}

const names = ["loop", "tailCall", "recurse", "wait"];
for (const name of names) {
    const thread = start(name);
    for (let i = 0; i < 6; ++i) {
        (i & 1 ? fullGC : edenGC)();
        new ArrayBuffer(8).transfer();
    }
    Atomics.store(cells, isDone, 1);
    Atomics.notify(cells, isDone);
    shouldBe(thread.join(), name);
}

if (typeof $vm === "object") {
    const threads = names.map(start);
    $vm.terminateThreads();
    for (const thread of threads)
        shouldThrow(() => thread.join(), Error);
}
