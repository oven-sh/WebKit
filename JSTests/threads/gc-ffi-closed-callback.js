//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false", "--zeroExecutableMemoryOnFree=1", "--useConcurrentJIT=0")
load("./resources/harness.js", "caller relative");

// A thunk returns after its thread has let the others collect. No test can stop it there, so these look at its code a little later,
// while the native function waits. Only the address is passed, since an argument would keep the cell alive.
const bind = (name, args, returns) => $vm.ffiFunction({ args, returns }, $vm.ffiFixture(name), name);
const codeAt = address => $vm.ffiRead(address, "u64");

function oneShot(func, returns = "ptr") {
    let callback = $vm.ffiCallback({ args: [], returns }, () => {
        callback.close();
        callback = null;
        return func();
    });
    return callback.ptr;
}

function callAndCollect(address) {
    const call = bind("ffi_call_cb_then_wait", ["function", "ptr"], "u32");
    const code = codeAt(address);
    const flag = new Uint32Array(new SharedArrayBuffer(4));
    const thread = new Thread(() => {
        try {
            return call(address, flag);
        } finally {
            Atomics.store(flag, 0, 2);
        }
    });
    while (!Atomics.load(flag, 0)) { }
    gc();
    const codeAfterwards = codeAt(address);
    Atomics.store(flag, 0, 2);
    shouldBe(codeAfterwards, code);
    return thread.join();
}

const tests = {
    returns() {
        shouldBe(callAndCollect(oneShot(() => Uint32Array.of(42))), 42);
    },

    throws() {
        shouldThrow(() => callAndCollect(oneShot(() => { throw new SyntaxError; })), SyntaxError);
    },

    nested() {
        const call = bind("ffi_call_cb_ret_ptr", ["function"], "ptr");
        const inner = oneShot(() => (fullGC(), 42));
        shouldBe(callAndCollect(oneShot(() => Uint32Array.of(call(inner)))), 42);
    },

    // On the root's thread the cell owns the string.
    stringDuringNextCallback() {
        const call = bind("ffi_pass_result_to_cb", ["function", "function"], "cstring");
        const first = oneShot(() => "hello", "cstring");
        const code = codeAt(first);
        const second = $vm.ffiCallback({ args: ["ptr"], returns: "cstring" }, string => {
            gc();
            shouldBe(codeAt(first), code);
            return $vm.ffiCString(string);
        });
        shouldBe(call(first, second), "hello");
    },

    // A concurrent compilation could keep one of the functions alive.
    freedAfterCall() {
        const call = bind("ffi_call_cb_ret_ptr", ["function"], "ptr");
        const references = new Thread(() => Array.from({ length: 20 }, () => {
            const func = () => 1;
            call(oneShot(func));
            return new WeakRef(func);
        })).join();
        gc();
        assert(references.every(reference => !reference.deref()));
    },
};

// FFI needs the JIT in the shell.
for (const name of $vm.useJIT() ? Object.keys(tests) : [])
    tests[name]();
