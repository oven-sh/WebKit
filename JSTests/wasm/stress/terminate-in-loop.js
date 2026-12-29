//@ runDefault("--useWasmLoopPolling=1", "--watchdog=100", "--watchdog-exception-ok")
//@ runDefault("--useWasmLoopPolling=1", "--watchdog=100", "--watchdog-exception-ok", "--useBBQJIT=0", "--useOMGJIT=0")
//@ runDefault("--useWasmLoopPolling=1", "--watchdog=100", "--watchdog-exception-ok", "--useOMGJIT=0")
//@ runDefault("--useWasmLoopPolling=1", "--watchdog=100", "--watchdog-exception-ok", "--useConcurrentJIT=0", "--thresholdForOMGOptimizeAfterWarmUp=0")

// (func (export "spin") (loop (loop (br 0))))
const bytes = new Uint8Array([
    0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    1, 4, 1, 0x60, 0, 0,
    3, 2, 1, 0,
    7, 8, 1, 4, 0x73, 0x70, 0x69, 0x6e, 0, 0,
    10, 12, 1, 10, 0, 0x03, 0x40, 0x03, 0x40, 0x0c, 0, 0x0b, 0x0b, 0x0b,
]);
new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports.spin();
