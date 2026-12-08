//@ skip if !$isWasmPlatform
//@ runDefault("--useWasmLoopPolling=1", "--useWasmIPInt=0", "--useDFGJIT=0", "--watchdog=300000", "--watchdog-exception-ok")
const MB = 1024 * 1024;
// (func (export "count") (param i32) (loop (br_if 0 (local.tee 0 (i32.sub (local.get 0) (i32.const 1))))))
const { count } = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array([
    0, 97, 115, 109, 1, 0, 0, 0, 1, 5, 1, 96, 1, 127, 0, 3, 2, 1, 0, 7, 9, 1, 5, 99, 111, 117, 110, 116, 0, 0,
    10, 16, 1, 14, 0, 3, 64, 32, 0, 65, 1, 107, 34, 0, 13, 0, 11, 11]))).exports;
count(1);

fullGC();
$vm.setHeapSizeLimit(8 * MB, 0, "terminate");
const first = new Array(2 * MB);
const second = new Array(MB / 8);
count(1e8);
$vm.crash();
