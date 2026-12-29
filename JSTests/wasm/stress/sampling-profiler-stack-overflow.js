// The stack is unwound below a zombie frame, which has no function.
if (platformSupportsSamplingProfiler()) {
    /*
        (module
            (func $recurse (export "recurse") (param $depth i32)
                (if (local.get $depth) (then (call $recurse (i32.sub (local.get $depth) (i32.const 1)))))))
    */
    const bytes = Uint8Array.fromBase64("AGFzbQEAAAABBQFgAX8AAwIBAAcLAQdyZWN1cnNlAAAKEAEOACAABEAgAEEBaxAACws=");
    const { recurse } = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;

    function check() {
        const startTime = Date.now();
        // A thread that is kept from running collects samples wherever it happens to be, so one batch proves nothing wrong.
        for (let inWasm = 0, total = 0; total < 40 || inWasm < 0.8 * total;) {
            if (Date.now() - startTime > 25000)
                throw new Error(`${inWasm} of ${total}`);
            if (total >= 40)
                inWasm = total = 0;
            startSamplingProfiler({ intervalInMicroseconds: 100, maximumStackDepth: 3 });
            try {
                recurse(-1);
            } catch { }
            pauseSamplingProfiler();
            for (const { frames } of releaseSamplingProfilerSamples().stackTraces) {
                inWasm += !!frames[0]?.includes("wasm-function");
                total++;
            }
        }
    }
    check();
    for (let i = 0; i < wasmTestLoopCount; i++)
        recurse(2);
    check();
}
