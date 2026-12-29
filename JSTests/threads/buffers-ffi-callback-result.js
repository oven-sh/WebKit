//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false")
load("./resources/harness.js", "caller relative");

// Calls func that many times from native code, which then sets the flag, waits for it to change, and reads the last result.
function callAndRead(func, { flag = new Uint32Array(1), count = 1, seconds = 0, returns = "ptr" } = { }) {
    const call = $vm.ffiFunction({ args: ["function", "ptr", "u32", "f64"], returns: "u32" }, $vm.ffiFixture("ffi_repeat_cb_then_wait"), "call");
    const callback = $vm.ffiCallback({ args: [], returns }, func);
    try {
        return call(callback, flag, count, seconds);
    } finally {
        callback.close();
    }
}

// The same on a Thread, with `meanwhile` between the last callback and the read.
function readAfter(func, meanwhile, options) {
    const flag = new Uint32Array(new SharedArrayBuffer(4));
    const thread = new Thread(() => {
        try {
            return callAndRead(func, { flag, seconds: Infinity, ...options });
        } finally {
            Atomics.store(flag, 0, 2);
        }
    });
    while (!Atomics.load(flag, 0)) { }
    try {
        meanwhile();
    } finally {
        Atomics.store(flag, 0, 2);
    }
    return thread.join();
}

const filled = source => new Uint32Array(source).fill(42);
const resizable = () => filled(new ArrayBuffer(16, { maxByteLength: 16 }));
const memoryThatMoves = () => new WebAssembly.Memory({ address: "i64", initial: 1n });
const isPinned = view => (view.buffer.transferToFixedLength(0), !view.buffer.detached);

const tests = {
    resize() {
        for (const returns of ["ptr", "cstring", "function"]) {
            for (const wrap of [view => view, view => view.buffer, view => new DataView(view.buffer)]) {
                const view = resizable();
                shouldBe(readAfter(() => wrap(view), () => view.buffer.resize(0), { returns }), 42);
                shouldBe(view.length, 0);
            }
        }
    },

    transfer() {
        for (const view of [filled(new ArrayBuffer(16)), filled(1 << 16), resizable()]) {
            shouldBe(readAfter(() => view, () => assert(isPinned(view))), 42);
            assert(!isPinned(view));
        }
    },

    // It has no buffer to pin, and lets go of its vector when it is detached.
    fastTypedArray() {
        const views = Array.from({ length: 200 }, () => filled(64));
        shouldBe(readAfter(() => views[100], () => {
            views.forEach(view => view.buffer.transfer(0));
            fullGC();
            for (let i = 0; i < 2000; ++i)
                views.push(new Uint32Array(64));
        }), 42);
    },

    callbackChangesLastResult() {
        const transfer = view => assert(!isPinned(view));
        const changes = [
            transfer,
            view => new Thread(() => transfer(view)).join(),
            view => callAndRead(() => transfer(view)),
            view => assert(view.buffer.transfer(8).resizable),
            view => (view.buffer.resize(0), shouldBe(view.length, 0)),
        ];
        for (const change of changes) {
            let last;
            const next = () => (last && change(last), last = resizable());
            shouldBe(callAndRead(next, { count: 3 }), 42);
            shouldBe(readAfter(next, () => { }, { count: 3 }), 42);
        }
    },

    onlyLastResult() {
        const views = [];
        const next = () => (views.push(resizable()), views.at(-1));
        shouldBe(readAfter(next, () => shouldBe(views.map(isPinned).join(), "false,false,true"), { count: 3 }), 42);
    },

    notAsPointer() {
        const view = resizable();
        shouldBe(readAfter(() => view, () => assert(!isPinned(view)), { returns: "u32" }), 0);
    },

    nested() {
        const [inner, outer] = [resizable(), resizable()];
        shouldBe(readAfter(() => (callAndRead(() => inner), outer), () => assert(!isPinned(inner) && isPinned(outer))), 42);
    },

    exception() {
        const view = resizable();
        let calls = 0;
        const next = () => {
            if (calls++)
                throw new SyntaxError;
            return view;
        };
        shouldThrow(() => readAfter(next, () => assert(!isPinned(view)), { count: 3 }), SyntaxError);
        shouldBe(calls, 2);
    },

    wasmFastMemory() {
        let memory;
        const view = (() => {
            memory = new WebAssembly.Memory({ initial: 1 });
            return WebAssemblyMemoryMode(memory) === "Signaling" && filled(memory.buffer);
        })();
        const growAndDrop = () => (memory.grow(1), memory = null);
        if (view)
            shouldBe(readAfter(() => view, () => (growAndDrop(), gc())), 42);
    },

    wasmMemoryThatMoves() {
        const memory = memoryThatMoves();
        const view = filled(memory.buffer);
        // grow() waits for the call, which therefore has to end by itself.
        shouldBe(readAfter(() => view, () => (memory.grow(1n), memoryThatMoves()), { seconds: 0.2 }), 42);
        shouldBe(callAndRead(() => (memory.grow(1n), memory.buffer), { count: 3 }), 42);
    },

    wasmMemoryThatHoldsNobodyUp() {
        const memory = memoryThatMoves();
        const view = filled(memory.buffer);
        const grow = () => memory.grow(1n);
        const results = [view, null];
        shouldBe(readAfter(() => results.shift(), grow, { count: 2 }), 0);
        assert(view.buffer.detached);
        shouldBe(readAfter(() => view, grow), 0);
        let own;
        shouldBe(readAfter(() => filled((own = memoryThatMoves()).buffer), grow), 42);
    },

    // The last, since it is for good.
    termination() {
        const view = resizable();
        const error = shouldThrow(() => readAfter(() => view, () => ($vm.terminateThreads(), assert(isPinned(view)))), Error);
        shouldBe(error.message, "Thread was terminated");
        assert(!isPinned(view));
    },
};

for (const name of $vm.useJIT() ? Object.keys(tests) : []) {
    if (globalThis.WebAssembly || !name.startsWith("wasm"))
        tests[name]();
}
