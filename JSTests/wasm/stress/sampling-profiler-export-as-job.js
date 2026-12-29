// The entry replaces the callee in its frame, which is no reason to keep another one.
if (platformSupportsSamplingProfiler()) {
    /*
        (module
            (func (export "spin") (param $count i32)
                (loop (br_if 0 (local.tee $count (i32.sub (local.get $count) (i32.const 1)))))))
    */
    const bytes = Uint8Array.fromBase64("AGFzbQEAAAABBQFgAX8AAwIBAAcIAQRzcGluAAAKEAEOAANAIABBAWsiAA0ACws=");
    const { spin } = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;

    async function check() {
        const startTime = Date.now();
        for (let inWasm = 0; inWasm < 20;) {
            if (Date.now() - startTime > 25000)
                throw new Error("out of time");
            startSamplingProfiler({ intervalInMicroseconds: 100 });
            await Promise.resolve(2e6).then(spin);
            pauseSamplingProfiler();
            for (const { frames, ledHere } of releaseSamplingProfilerSamples().stackTraces) {
                if (!frames.some(name => name.includes("wasm-function")))
                    continue;
                if (ledHere !== undefined)
                    throw new Error(`${frames} after ${ledHere}`);
                inWasm++;
            }
        }
    }
    await check();
    for (let i = 0; i < wasmTestLoopCount; i++)
        spin(1);
    await check();
}
