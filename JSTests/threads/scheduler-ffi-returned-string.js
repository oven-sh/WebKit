//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0")
load("./resources/harness.js", "caller relative");

// The string that a callback has returned lasts until the same Thread calls it again.
if ($vm.useJIT()) {
    const callForString = $vm.ffiFunction({ args: ["function"], returns: "ptr" }, $vm.ffiFixture("ffi_call_cb_ret_cstring"), "callForString");
    const name = $vm.ffiCallback({ args: [], returns: "cstring" }, () => "thread " + Thread.current.id);
    const state = { calls: 0 };
    inParallel(4, () => {
        const pointer = callForString(name);
        Atomics.add(state, "calls", 1);
        while (Atomics.load(state, "calls") < 4);
        shouldBe($vm.ffiCString(pointer), "thread " + Thread.current.id);
    });
}
