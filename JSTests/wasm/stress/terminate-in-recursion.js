//@ runDefault("--watchdog=500", "--watchdog-exception-ok", "--useBBQJIT=0", "--useOMGJIT=0")
//@ runDefault("--watchdog=500", "--watchdog-exception-ok", "--useWasmIPInt=0", "--useOMGJIT=0")
//@ runDefault("--watchdog=500", "--watchdog-exception-ok", "--useWasmIPInt=0", "--useConcurrentJIT=0", "--thresholdForOMGOptimizeAfterWarmUp=0", "--thresholdForOMGOptimizeSoon=0")

// (func $fork (export "fork") (param $n i32) (if (local.get $n) (then <recurse> <recurse>)))
const recurse = [0x20, 0, 0x41, 1, 0x6b, 0x10, 0]; // (call $fork (i32.sub (local.get $n) (i32.const 1)))
const bytes = new Uint8Array([
    0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    1, 5, 1, 0x60, 1, 0x7f, 0,
    3, 2, 1, 0,
    7, 8, 1, 4, 0x66, 0x6f, 0x72, 0x6b, 0, 0,
    10, 23, 1, 21, 0, 0x20, 0, 0x04, 0x40, ...recurse, ...recurse, 0x0b, 0x0b,
]);
const { fork } = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
fork(10);
fork(64);
throw new Error("not terminated");
