//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false", "--zeroExecutableMemoryOnFree=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

const bind = (name, args, returns) => $vm.ffiFunction({ args, returns }, $vm.ffiFixture(name), name);
const newFlag = () => new Uint32Array(new SharedArrayBuffer(4));
// A call that optimized code makes itself has no frame.
const isOptimizedCall = name => requiredTier < 2 || !new Error().stack.includes(name);

function until(condition) {
    for (const pause = new Int32Array(newFlag().buffer); !condition();)
        Atomics.wait(pause, 0, 0, 0.1);
}

function repeatUntilOptimized(count, step) {
    for (const isLast = countRunsInTier(count, step); !isLast(step());) { }
}

const tests = {
    conversions() {
        const addInts = bind("ffi_add_i32", ["i32", "i32"], "i32"), addFloats = bind("ffi_add_f32", ["f32", "f32"], "f32");
        const addLongs = bind("ffi_add_i64", ["i64", "i64"], "i64"), sum = bind("ffi_sum_i32_9", Array(9).fill("i32"), "i64_fast");
        const echoByte = bind("ffi_echo_i8", ["i8"], "i8"), echoPointer = bind("ffi_echo_ptr", ["ptr"], "ptr"), length = bind("ffi_strlen", ["cstring"], "u32");
        runOptimized((i, thread) => {
            i &= 0xfff;
            shouldBe(addInts(i, thread), i + thread);
            shouldBe(addFloats(i + 0.5, thread), i + thread + 0.5);
            shouldBe(addLongs(1n << 40n, i), (1n << 40n) + BigInt(i));
            shouldBe(sum(i, 1, 2, 3, 4, 5, 6, 7, thread), i + thread + 28);
            shouldBe(echoByte(i), i << 24 >> 24);
            shouldBe(echoPointer(i & 1 ? 2 ** 40 + i : null), i & 1 ? 2 ** 40 + i : null);
            shouldBe(length("é".repeat(thread)), 2 * thread);
            shouldBe($vm.ffiArenaDepth(), 0);
            return currentTier() >= requiredTier;
        });
    },

    // Every tier gives a whole number as an int32, or code that has been compiled for one would keep exiting.
    floats() {
        const echoDouble = bind("ffi_echo_f64", ["f64"], "f64"), echoFloat = bind("ffi_echo_f32", ["f32"], "f32");
        const values = [0, -0, 1, -1, 0.5, 2 ** 31, -(2 ** 31), NaN, Infinity], table = [0, 1, 2, 3];
        runOptimized(i => {
            const value = values[i % values.length];
            assert(Object.is(echoDouble(value), value), `${value} as a double`);
            assert(Object.is(echoFloat(value), value), `${value} as a float`);
            return currentTier() >= requiredTier;
        });
        runOptimized(i => {
            shouldBe(table[echoDouble(i & 3)] + table[echoFloat(i & 3)], 2 * (i & 3));
            return currentTier() >= requiredTier;
        });
    },

    // A callback runs on its caller's Thread, and can collect, throw and change what the caller has loaded.
    callbacks() {
        const call = bind("ffi_call_cb_i32", ["function", "i32"], "i32");
        const states = [0, 1, 2].map(() => ({ value: 0, isOptimized: false }));
        const callback = $vm.ffiCallback({ args: ["i32"], returns: "i32" }, thread => {
            const state = states[thread];
            state.isOptimized = isOptimizedCall("ffi_call_cb_i32");
            if (!(++state.value & 127))
                edenGC();
            if (!(state.value & 15))
                throw state;
            return Thread.current.id;
        });
        const address = callback.ptr;
        runOptimized((i, thread) => {
            const state = states[thread], before = state.value, young = [i], tier = currentTier();
            let result;
            try {
                result = call(address, thread);
            } catch (error) {
                result = error;
            }
            shouldBe(state.value, before + 1);
            shouldBe(result, state.value & 15 ? Thread.current.id : state);
            shouldBe(young[0], i);
            return tier >= requiredTier && state.isOptimized;
        });
        callback.close();
    },

    // A call that waits holds up no collection. It keeps the result of its callback, and sees what has changed meanwhile.
    waiting() {
        const call = bind("ffi_repeat_cb_then_wait", ["function", "ptr", "u32", "f64"], "u32"), addressOf = bind("ffi_echo_ptr", ["ptr"], "ptr");
        let isOptimized, tier;
        const callback = $vm.ffiCallback({ args: [], returns: "ptr" }, () => {
            isOptimized = tier >= requiredTier && isOptimizedCall("ffi_repeat_cb_then_wait");
            return new Uint32Array(new ArrayBuffer(4, { maxByteLength: 4 })).fill(42);
        });
        const address = callback.ptr;

        // Compiles a new function for addresses, and lets it wait once with the given pointer.
        let number = 0;
        function waitOnce(flag, pointer, meanwhile, viewOfFlag = () => flag) {
            const base = { folded: 1 }, object = Object.create(base), unused = newFlag(), addressOfUnused = addressOf(unused);
            const wait = new Function("call", "address", "object", "note", `return function wait${++number}(pointer, count, seconds) {
                note(currentTier());
                return object.folded + call(address, pointer, count, seconds) + object.folded;
            }`)(call, address, object, value => tier = value);
            noInline(wait);
            const thread = new Thread(() => {
                repeatUntilOptimized(1, () => (wait(addressOfUnused, 0, -0.5), tier >= requiredTier && (wait(addressOfUnused, 1, -0.5), isOptimized)));
                return wait(pointer, 1, Infinity) + unused.length;
            });
            let hasEnded = false;
            const watcher = new Thread(() => {
                try {
                    return thread.join();
                } finally {
                    hasEnded = true;
                }
            });
            until(() => Atomics.load(flag, 0) || hasEnded);
            try {
                meanwhile();
                base.folded = 100;
                fullGC();
            } finally {
                Atomics.store(viewOfFlag(), 0, 2);
            }
            shouldBe(watcher.join(), 144);
        }

        repeatUntilOptimized(1, () => {
            const flag = newFlag();
            waitOnce(flag, addressOf(flag), () => { });
            return isOptimized;
        });

        // A buffer is pinned also where the code has only seen addresses.
        const flag = new Uint32Array(1 << 16);
        // If it is not, the call waits on the bytes of the new buffer.
        let moved;
        waitOnce(flag, flag, () => {
            moved = flag.buffer.transfer();
            shouldBe(flag.length, 1 << 16);
        }, () => flag.length ? flag : new Uint32Array(moved));
        callback.close();
    },
};

// FFI needs the JIT in the shell.
for (const name of $vm.useJIT() ? Object.keys(tests) : [])
    tests[name]();
