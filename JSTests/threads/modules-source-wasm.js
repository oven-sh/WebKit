//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--useSourcePhaseImports=1")
load("./resources/harness.js", "caller relative");
load("./resources/source-phase.js", "caller relative");

asyncTest(async () => {
    // What this module imports does not exist, and is not loaded.
    const ways = [
        loader => loader.importSource("./missing-import.wasm"),
        loader => loader.importModule("./wasm-source.js").then(namespace => namespace.module),
    ];
    for (let round = 0; round < 20; ++round) {
        const loader = await newLoader();
        const load = async index => {
            const module = await ways[index & 1](loader);
            new WebAssembly.Instance(module, { "./does-not-exist.js": { f() { } } });
            return module;
        };
        const pending = round & 2 ? load(round) : null;
        const modules = await Promise.all(inParallel(4, load));
        for (const module of modules)
            shouldBe(module, await (pending ?? load(round)));
    }

    // The instance belongs to the thread that evaluates the module, whichever has imported its source.
    globalThis.body = () => () => 42;
    const onThisThread = func => func();
    for (const [first, second] of [[onThisThread, onOtherThread], [onOtherThread, onThisThread], [onOtherThread, onOtherThread]]) {
        const loader = await newLoader();
        const module = await first(() => loader.importSource("./caller.wasm"));
        const call = await second(async () => {
            const { call, memory } = await loader.importModule("./caller.wasm");
            fullGC();
            memory.grow(1);
            shouldBe(call(), 42);
            shouldBe(new Int32Array(memory.buffer)[0], 42);
            return call;
        });
        first(() => shouldThrow(call, ConcurrentAccessError));
        shouldBe(await loader.importSource("./caller.wasm"), module);
    }
});
