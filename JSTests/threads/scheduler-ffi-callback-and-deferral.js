//@ slow!
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--maxJSThreads=4")
load("./resources/harness.js", "caller relative");

const set = (state, key) => (Atomics.store(state, key, 1), Atomics.notify(state, key));
const wait = (state, key) => Atomics.wait(state, key, 0);
const bind = (name, args, returns) => $vm.ffiFunction({ args, returns }, $vm.ffiFixture(name), name);

// Whether a collection can happen while the native function goes on after its callback.
function collectsAfterCallback(deferralBeginsThere) {
    const state = { begin: 0, began: 0, end: 0, ended: 0 };
    const begin = () => (set(state, "begin"), wait(state, "began"));
    const end = () => (set(state, "end"), wait(state, "ended"));
    const targets = Array.from({ length: 50 }, () => ({ }));
    const references = new Thread(() => targets.map(target => new WeakRef(target))).join();
    const word = new Uint32Array(new SharedArrayBuffer(4));
    const waiter = new Thread(() => {
        wait(state, "begin");
        $vm.withCollectionsDeferred(() => (set(state, "began"), wait(state, "end")));
        set(state, "ended");
    });
    const caller = new Thread(() => {
        const callback = $vm.ffiCallback({ args: [], returns: "ptr" }, () => (deferralBeginsThere ? begin() : end(), word));
        if (!deferralBeginsThere)
            begin();
        bind("ffi_call_cb_then_wait", ["function", "ptr"], "u32")(callback, word);
        end();
    });
    while (!Atomics.load(word, 0)) { }
    targets.fill(null);
    fullGC();
    const didCollect = references.some(reference => !reference.deref());
    Atomics.store(word, 0, 0);
    caller.join();
    waiter.join();
    return didCollect;
}

if ($vm.useJIT()) {
    // These use up the helpers, so later calls are made on the carrier.
    const states = [1, 2, 3, 4].map(() => ({ called: 0, end: 0 }));
    for (const state of states) {
        new Thread(() => {
            bind("ffi_call_cb_void", ["function"], "void")($vm.ffiCallback({ args: [], returns: "void" }, () => set(state, "called")));
            wait(state, "end");
        });
        wait(state, "called");
    }
    const results = [true, false].map(collectsAfterCallback);
    states.forEach(state => set(state, "end"));
    shouldBe(results.join(), "false,true");
}
