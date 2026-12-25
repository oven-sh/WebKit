//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

// Structs go from one thread's instance to another's.
const instantiate = () => new WebAssembly.Instance(new WebAssembly.Module(wasmBytes.lists)).exports;
const state = { head: null };
inParallel(4, thread => {
    const { make, setNext, sum } = instantiate();
    Atomics.compareExchange(state, "head", null, make(1));
    for (let i = 0; i < 2000; ++i) {
        setNext(state.head, make(200));
        if (i === thread * 500)
            (thread & 1 ? fullGC : edenGC)();
        shouldBe(sum(state.head), 20101);
    }
});
fullGC();
shouldBe(instantiate().sum(state.head), 20101);
