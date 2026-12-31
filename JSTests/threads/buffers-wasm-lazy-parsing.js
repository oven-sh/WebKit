//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--useWasmIPIntLazyParsing=1")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

// Threads make the first call of the same function.
const modules = Array.from({ length: 300 }, () => new WebAssembly.Module(wasmBytes.lists));
inParallel(4, () => {
    for (const module of modules) {
        const { make, sum } = new WebAssembly.Instance(module).exports;
        shouldBe(sum(make(10)), 55);
    }
});
