//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

// The frame that overflows gets a callee which the main thread has allocated. A compiled handler of WebAssembly would take
// the VM from that, so none may run.
inParallel(2, () => {
    const { recurse } = new WebAssembly.Instance(new WebAssembly.Module(wasmBytes.endless)).exports;
    let overflows;
    const callback = () => overflows && recurse();
    const { catches } = new WebAssembly.Instance(new WebAssembly.Module(wasmBytes.catcher), { env: { callback } }).exports;
    for (let i = 0; i <= 20000; ++i) {
        overflows = !(i % 5000);
        if (overflows)
            shouldThrow(catches, RangeError);
        else
            shouldBe(catches(), 0);
    }
    shouldThrow(recurse, RangeError);
});
