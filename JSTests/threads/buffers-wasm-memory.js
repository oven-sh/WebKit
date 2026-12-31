//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

const pageSize = 65536;

// Any thread can grow a shared memory.
{
    const module = new WebAssembly.Module(wasmBytes.shared);
    const memory = new WebAssembly.Memory({ initial: 1, maximum: 64, shared: true });
    inParallel(4, () => {
        const { exports } = new WebAssembly.Instance(module, { env: { memory } });
        for (let i = 0; i < 15; ++i) {
            const address = (i & 1 ? exports.grow() : memory.grow(1)) * pageSize;
            exports.add(address);
            exports.add(0);
            shouldBe(new Int32Array(memory.buffer)[address / 4], 1);
        }
        shouldThrow(() => exports.add(64 * pageSize), WebAssembly.RuntimeError);
    });
    shouldBe(memory.buffer.byteLength, 61 * pageSize);
    shouldBe(new Int32Array(memory.buffer)[0], 60);
}

// Other threads store to the buffer of an unshared memory while it grows, and perhaps moves.
for (const isResizable of WebAssembly.Memory.prototype.toResizableBuffer ? [false, true] : [false]) {
    const { exports } = new WebAssembly.Instance(new WebAssembly.Module(wasmBytes.own), { env: { callback() { } } });
    const state = { buffer: isResizable ? exports.memory.toResizableBuffer() : exports.memory.buffer, added: 0, done: false };
    const threads = [0, 1].map(() => new Thread(() => {
        if (isResizable)
            shouldThrow(() => state.buffer.resize(64 * pageSize), ConcurrentAccessError);
        while (!Atomics.load(state, "done")) {
            try {
                const view = new Int32Array(state.buffer);
                for (let i = 0; i < 100; ++i) {
                    Atomics.add(view, 0, 1);
                    Atomics.add(state, "added", 1);
                }
            } catch (error) {
                assert(error instanceof TypeError, String(error));
            }
        }
    }));
    for (let i = 0; i < 20; ++i) {
        for (const before = state.added; Atomics.load(state, "added") === before;) { }
        shouldBe(i & 1 ? exports.grow() : exports.memory.grow(1), i + 1);
        state.buffer = exports.memory.buffer;
    }
    Atomics.store(state, "done", true);
    threads.forEach(thread => thread.join());
    shouldBe(new Int32Array(state.buffer)[0], state.added);
}
