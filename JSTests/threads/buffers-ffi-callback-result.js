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
const readAfter = (func, meanwhile, options) => whileCallWaits(flag => callAndRead(func, { flag, seconds: Infinity, ...options }), meanwhile);

// Native code calls `first`, waits for `meanwhile`, and returns second(argument).
function betweenCallbacks(first, meanwhile, second, argument = null) {
    const call = $vm.ffiFunction({ args: ["function", "ptr", "function", "ptr"], returns: "u32" }, $vm.ffiFixture("ffi_wait_between_cbs"), "call");
    return whileCallWaits(flag => call($vm.ffiCallback({ args: [], returns: "ptr" }, first), flag, $vm.ffiCallback({ args: ["ptr"], returns: "u32" }, second), argument), meanwhile);
}

// Native code returns second(first()).
function passResult(first, second) {
    const call = $vm.ffiFunction({ args: ["function", "function"], returns: "ptr" }, $vm.ffiFixture("ffi_pass_result_to_cb"), "call");
    return call($vm.ffiCallback({ args: [], returns: "ptr" }, first), $vm.ffiCallback({ args: ["ptr"], returns: "ptr" }, second));
}

function whileCallWaits(call, meanwhile) {
    const flag = new Uint32Array(new SharedArrayBuffer(4));
    const thread = new Thread(() => {
        try {
            return call(flag);
        } finally {
            Atomics.store(flag, 0, 2);
        }
    });
    while (!Atomics.load(flag, 0)) { }
    if (Atomics.load(flag, 0) === 2)
        thread.join();
    try {
        meanwhile();
    } finally {
        Atomics.store(flag, 0, 2);
    }
    return thread.join();
}

const filled = source => new Uint32Array(source).fill(42);
const resizable = () => filled(new ArrayBuffer(16, { maxByteLength: 16 }));
const memoryThatMoves = limits => new WebAssembly.Memory({ address: "i64", initial: 1n, ...limits });
const counted = () => filled($vm.createCountedBuffer());
const shouldBeUnfreed = count => shouldBe($vm.numberOfCountedBuffers(), count);
const addressOf = view => $vm.ffiFunction({ args: ["ptr"], returns: "ptr" }, $vm.ffiFixture("ffi_echo_ptr"), "addressOf")(view);
const kinds = [() => filled(new ArrayBuffer(16)), () => filled(1 << 16), resizable];

// Detaches it, and overwrites whatever that has freed.
function free(buffer) {
    const { byteLength } = buffer;
    buffer.transferToFixedLength(0);
    assert(buffer.detached);
    reuse(byteLength);
}

const reuse = byteLength => Array.from({ length: 20 }, () => new Uint8Array(new ArrayBuffer(byteLength)).fill(7));

const tests = {
    // The first, since it needs a transfer from before there is any Thread.
    transferBeforeFirstThread() {
        const view = resizable();
        shouldBe(passResult(() => view, address => {
            const moved = view.buffer.transfer();
            new Thread(() => moved.resize(0)).join();
            return $vm.ffiRead(address, "u32");
        }), 42);
    },

    argumentWithoutBuffer() {
        const view = filled(1 << 16);
        shouldBe(passResult(() => view, address => (new Thread(() => free(view.buffer)).join(), $vm.ffiRead(address, "u32"))), 42);
    },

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
        for (const make of kinds) {
            const view = make();
            shouldBe(readAfter(() => view, () => free(view.buffer)), 42);
        }
    },

    // Native code may have said that it is done, so this has to be a real transfer.
    bytesAreNotCopied() {
        for (const make of kinds) {
            for (const move of [buffer => buffer.transfer(), buffer => structuredClone(buffer, { transfer: [buffer] })]) {
                const view = make();
                let moved;
                shouldBe(readAfter(() => view, () => (moved = new Uint32Array(move(view.buffer))).fill(43)), 43);
                assert(view.buffer.detached);
                reuse(moved.byteLength);
                shouldBe(moved[0], 43);
            }
        }
    },

    receiverLetsGo() {
        const ways = [
            buffer => free(buffer.transfer().transfer()),
            buffer => buffer.resizable && buffer.transfer().resize(0),
            buffer => buffer.transfer(0),
            buffer => void buffer.transfer(),
        ];
        for (const make of kinds) {
            for (const letGo of ways) {
                const view = make();
                const { byteLength } = view;
                shouldBe(readAfter(() => view, () => (letGo(view.buffer), gc(), reuse(byteLength))), 42);
            }
        }
    },

    // The second call has them from the buffer that received them, and ends first.
    twoCalls() {
        for (const make of kinds) {
            const view = make();
            const { byteLength } = view;
            shouldBe(readAfter(() => view, () => {
                const moved = view.buffer.transfer();
                shouldBe(readAfter(() => moved, () => free(moved)), 42);
                reuse(byteLength);
            }), 42);
        }
    },

    // Its vector is in the collected heap.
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
        const transfer = view => free(view.buffer);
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

    lastOfSeveral() {
        for (const make of [resizable, counted]) {
            const views = [];
            const next = () => (views.push(make()), views.at(-1));
            shouldBe(readAfter(next, () => (views.forEach(view => free(view.buffer)), shouldBeUnfreed(+(make === counted))), { count: 3 }), 42);
            shouldBeUnfreed(0);
        }
    },

    releasedByLastOwner() {
        for (const receiverGoesFirst of [true, false]) {
            const view = counted();
            let moved;
            shouldBe(readAfter(() => view, () => {
                shouldBe(readAfter(() => view, () => moved = view.buffer.transfer().transfer()), 42);
                if (receiverGoesFirst)
                    free(moved);
                shouldBeUnfreed(1);
            }), 42);
            if (!receiverGoesFirst) {
                shouldBeUnfreed(1);
                free(moved);
            }
            shouldBeUnfreed(0);
        }
    },

    releasedBeforeNextCallback() {
        for (const [offset, unfreed] of [[-1, 0], [0, 1], [16, 1], [17, 0]]) {
            const view = counted();
            shouldBe(betweenCallbacks(() => view, () => (free(view.buffer), shouldBeUnfreed(1)), () => $vm.numberOfCountedBuffers(), addressOf(view) + offset), unfreed);
        }
    },

    argumentOfNextCallback() {
        const read = address => $vm.ffiRead(address, "u32");
        const ways = [...kinds, counted].map(make => [make, free]).concat([[resizable, buffer => buffer.resize(0)]]);
        for (const [make, letGo] of ways) {
            for (const offset of [0, 12]) {
                const [before, during] = [make(), make()];
                shouldBe(betweenCallbacks(() => before, () => letGo(before.buffer), read, addressOf(before) + offset), 42);
                const letGoAndRead = address => (new Thread(() => letGo(during.buffer)).join(), read(address));
                shouldBe(betweenCallbacks(() => during, () => { }, letGoAndRead, addressOf(during) + offset), 42);
                shouldBeUnfreed(0);
            }
        }
    },

    argumentBeyondView() {
        const view = filled(new ArrayBuffer(16, { maxByteLength: 1 << 20 }));
        const growAndFree = () => (view.buffer.resize(8192), view.fill(43), free(view.buffer));
        shouldBe(betweenCallbacks(() => view.subarray(1, 2), growAndFree, address => $vm.ffiRead(address, "u32"), addressOf(view) + 4096), 43);
    },

    notAsPointer() {
        for (const make of [resizable, counted]) {
            const view = make();
            shouldBe(readAfter(() => view, () => (free(view.buffer), shouldBeUnfreed(0)), { returns: "u32" }), 0);
        }
    },

    nested() {
        for (const make of [resizable, counted]) {
            const [inner, outer] = [make(), make()];
            shouldBe(readAfter(() => (callAndRead(() => inner), outer), () => (free(inner.buffer), free(outer.buffer), shouldBeUnfreed(+(make === counted)))), 42);
            shouldBeUnfreed(0);
        }
    },

    exception() {
        for (const make of [resizable, counted]) {
            const view = make();
            let calls = 0;
            const next = () => {
                if (calls++)
                    throw new SyntaxError;
                return view;
            };
            shouldThrow(() => readAfter(next, () => (free(view.buffer), shouldBeUnfreed(0)), { count: 3 }), SyntaxError);
            shouldBe(calls, 2);

            const passed = make();
            shouldThrow(() => betweenCallbacks(() => passed, () => (free(passed.buffer), shouldBeUnfreed(+(make === counted))), next, addressOf(passed)), SyntaxError);
            shouldBeUnfreed(0);
        }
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

    // The native function waits for a thread that stops the others, or that needs its carrier.
    wasmMemoryThatMoves() {
        const make = limits => filled(memoryThatMoves(limits).buffer);
        for (const view of [make(), make({ maximum: 1n }), new Thread(make).join()]) {
            for (const meanwhile of [() => new ArrayBuffer(8).transfer(), () => resizable().buffer.resize(0), () => new Thread(() => { }).join()])
                shouldBe(readAfter(() => view, meanwhile), 42);
        }
        const memory = memoryThatMoves();
        filled(memory.buffer);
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
        const [first, second] = [resizable(), counted()];
        const shouldBeTerminated = (view, meanwhile) => shouldBe(shouldThrow(() => readAfter(() => view, meanwhile), Error).message, "Thread was terminated");
        shouldBeTerminated(first, () => shouldBeTerminated(second, () => {
            $vm.terminateThreads();
            free(first.buffer);
            free(second.buffer);
            shouldBeUnfreed(1);
        }));
        shouldBeUnfreed(0);
        free(resizable().buffer);
    },
};

for (const name of $vm.useJIT() ? Object.keys(tests) : []) {
    if (globalThis.WebAssembly || !name.startsWith("wasm"))
        tests[name]();
}
