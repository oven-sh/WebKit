//@ requireOptions("--forceSamplingProfilerToMissStacks=1")
import * as assert from "../assert.js";

/*
    (module
        (import "e" "run" (func $run))
        (func (export "f") (call $run)))
*/
const bytes = Uint8Array.fromBase64("AGFzbQEAAAABBAFgAAACCQEBZQNydW4AAAMCAQAHBQEBZgABCgYBBAAQAAs=");

// What the VM has entered is known to a profiler that is only created from there. The frame that enters WebAssembly does not keep its callee.
if (platformSupportsSamplingProfiler()) {
    function run() {
        const profiler = createSamplingProfiler({ intervalInMicroseconds: 100, recordsSamplesWithoutFrames: true });
        const found = new Set;
        for (const end = Date.now() + 50000; !found.size && Date.now() < end;) {
            const { stackTraces, withoutFrames } = profiler.releaseSamples();
            for (const { frames } of stackTraces)
                found.add(frames.join());
            for (const { state } of withoutFrames) {
                if (state !== "GarbageCollector")
                    found.add(state);
            }
        }
        profiler.shutdown();
        assert.eq([...found].join(), f.name);
        asyncTestPassed();
    }
    const { f } = new WebAssembly.Instance(new WebAssembly.Module(bytes), { e: { run } }).exports;
    asyncTestStart(1);
    setTimeout(f, 0);
}
