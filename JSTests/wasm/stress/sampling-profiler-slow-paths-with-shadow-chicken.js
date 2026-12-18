//@ requireOptions("--alwaysUseShadowChicken=1", "--thresholdForBBQOptimizeAfterWarmUp=1000000000")

// With a debugger, too, the top frame is known while IPInt waits for a slow path. What starts in IPInt stays there,
// so there is no loop count to reach.

// (module
//     (type $array (array (mut i32)))
//     (memory 1)
//     (func (export "arrayNew") (param $count i32)
//         (loop $loop
//             (drop (array.new $array (i32.const 1) (i32.const 20000)))
//             (br_if $loop (local.tee $count (i32.sub (local.get $count) (i32.const 1))))))
//     (func (export "memoryGrow") (param $count i32)
//         (loop $loop
//             (drop (memory.grow (i32.const 0)))
//             (br_if $loop (local.tee $count (i32.sub (local.get $count) (i32.const 1)))))))
const bytes = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x88, 0x80, 0x80, 0x80, 0x00, 0x02, 0x5e,
    0x7f, 0x01, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x83, 0x80, 0x80, 0x80, 0x00, 0x02, 0x01, 0x01, 0x05,
    0x83, 0x80, 0x80, 0x80, 0x00, 0x01, 0x00, 0x01, 0x07, 0x99, 0x80, 0x80, 0x80, 0x00, 0x02, 0x08,
    0x61, 0x72, 0x72, 0x61, 0x79, 0x4e, 0x65, 0x77, 0x00, 0x00, 0x0a, 0x6d, 0x65, 0x6d, 0x6f, 0x72,
    0x79, 0x47, 0x72, 0x6f, 0x77, 0x00, 0x01, 0x0a, 0xb6, 0x80, 0x80, 0x80, 0x00, 0x02, 0x98, 0x80,
    0x80, 0x80, 0x00, 0x00, 0x03, 0x40, 0x41, 0x01, 0x41, 0xa0, 0x9c, 0x01, 0xfb, 0x06, 0x00, 0x1a,
    0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00, 0x0b, 0x0b, 0x93, 0x80, 0x80, 0x80, 0x00,
    0x00, 0x03, 0x40, 0x41, 0x00, 0x40, 0x00, 0x1a, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d,
    0x00, 0x0b, 0x0b,
]);

if (platformSupportsSamplingProfiler()) {
    const { exports } = new WebAssembly.Instance(new WebAssembly.Module(bytes));
    function caller(callee) { callee(50); }
    noInline(caller);

    for (const name of Object.keys(exports)) {
        const startTime = Date.now();
        // A thread that is kept from running collects samples wherever it happens to be, so one batch proves nothing wrong.
        for (let inWasm = 0, total = 0; total < 40 || inWasm < 0.8 * total;) {
            if (Date.now() - startTime > 25000)
                throw new Error(`${name}: ${inWasm} of ${total}`);
            if (total >= 40)
                inWasm = total = 0;
            startSamplingProfiler({ intervalInMicroseconds: 100, recordsSamplesWithoutFrames: true });
            for (const end = preciseTime() + 0.002; preciseTime() < end;)
                caller(exports[name]);
            pauseSamplingProfiler();
            for (const { frames } of releaseSamplingProfilerSamples().stackTraces) {
                // A stack that was missed has its outermost frame.
                inWasm += frames.includes("caller") && frames[0].includes("wasm-function");
                total += frames.includes("caller") || frames.length === 1;
            }
        }
    }
}
