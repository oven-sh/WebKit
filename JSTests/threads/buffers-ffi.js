//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false")
load("./resources/harness.js", "caller relative");

function test() {
    const bind = (name, args, returns) => $vm.ffiFunction({ args, returns }, $vm.ffiFixture(name), name);

    // The first use of FFI in the realm is a race too.
    const [strlen] = inParallel(4, () => bind("ffi_strlen", ["cstring"], "u32"));
    const callWithInt = bind("ffi_call_cb_i32", ["function", "i32"], "i32");
    const callForString = bind("ffi_call_cb_ret_cstring", ["function"], "ptr");
    const nested = $vm.ffiCallback({ args: ["i32"], returns: "i32" }, depth => {
        if (depth < 0)
            throw new RangeError;
        return depth ? callWithInt(nested, depth - 1) : Thread.current.id;
    });
    const name = $vm.ffiCallback({ args: [], returns: "cstring" }, () => "thread " + Thread.current.id);
    inParallel(4, thread => {
        for (let i = 0; i < 300; ++i) {
            shouldBe(strlen("é".repeat(i + thread)), 2 * (i + thread));
            shouldBe(callWithInt(nested, i % 4), Thread.current.id);
            shouldThrow(() => callWithInt(nested, -1), RangeError);
            shouldBe($vm.ffiCString(callForString(name)), "thread " + Thread.current.id);
            const own = $vm.ffiCallback({ args: ["i32"], returns: "i32" }, x => (i === 50 * thread && fullGC(), x + 1));
            shouldBe(callWithInt(own, i), i + 1);
            own.close();
        }
    });
    inParallel(4, () => nested.close());

    // A call that blocks holds up neither a collection nor a detach, and keeps the memory that it was given.
    const callThenWait = bind("ffi_call_cb_then_wait", ["function", "ptr"], "u32");
    const makeResult = $vm.ffiCallback({ args: [], returns: "ptr" }, () => new Uint32Array(new ArrayBuffer(4, { maxByteLength: 4 })).fill(42));
    for (const flag of [new Uint32Array(1 << 16), new Uint32Array(new ArrayBuffer(4))]) {
        const thread = new Thread(() => callThenWait(makeResult, flag));
        while (!Atomics.load(flag, 0)) { }
        flag.buffer.transfer(0);
        fullGC();
        Atomics.store(flag, 0, 2);
        shouldBe(thread.join(), 42);
        flag.buffer.transfer(0);
        shouldBe(flag.length, 0);
    }
}

if ($vm.useJIT())
    test();
