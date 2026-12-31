//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false")
load("./resources/harness.js", "caller relative");

// A Thread does not keep what callbacks have returned that are gone, but it does keep it for a native function that still runs.
if ($vm.useJIT()) {
    const bind = (name, args, returns) => $vm.ffiFunction({ args, returns }, $vm.ffiFixture(name), name);
    const callForString = bind("ffi_call_cb_ret_cstring", ["function"], "ptr");
    const passResult = bind("ffi_pass_result_to_cb", ["function", "function"], "cstring");
    const returning = string => $vm.ffiCallback({ args: [], returns: "cstring" }, () => string);

    new Thread(() => {
        const megabyte = "a".repeat(1 << 20);
        (() => {
            // All at once, or they would have the same addresses in turn.
            const callbacks = Array.from({ length: 500 }, () => returning(megabyte));
            callbacks.forEach(callback => callForString(callback));
            callbacks.forEach(callback => callback.close());
        })();
        const before = MemoryFootprint().current;
        // The allocator gives memory back a little later.
        for (const end = Date.now() + 20000; MemoryFootprint().current > before - (150 << 20);) {
            assert(Date.now() < end, MemoryFootprint().current + " after " + before);
            gc();
            callForString(returning("short"));
        }

        const kept = Array.from({ length: 100 }, (_, i) => returning("kept " + i));
        const pointers = kept.map(callback => callForString(callback));
        // The native function holds this string, and nothing the callback that has returned it.
        const first = $vm.ffiCallback({ args: [], returns: "ptr" }, () => {
            const callback = returning("first");
            const pointer = callForString(callback);
            callback.close();
            return pointer;
        });
        const second = $vm.ffiCallback({ args: ["ptr"], returns: "cstring" }, pointer => {
            for (let i = 0; i < 300; ++i) {
                const callback = returning("other");
                callForString(callback);
                callback.close();
                if (!(i % 50))
                    gc();
            }
            return $vm.ffiCString(pointer);
        });
        shouldBe(passResult(first, second), "first");
        gc();
        callForString(returning("last"));
        pointers.forEach((pointer, i) => shouldBe($vm.ffiCString(pointer), "kept " + i));
        shouldBe(kept.length, 100);
    }).join();
}
