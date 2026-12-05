//@ skip if !$isWasmPlatform
//@ runDefault("--useWasmIPInt=0", "--useOMGJIT=0")
//@ runDefault("--useWasmIPInt=0", "--useConcurrentJIT=0", "--thresholdForOMGOptimizeAfterWarmUp=0", "--thresholdForOMGOptimizeSoon=0")
//@ runDefault("--useWasmIPInt=0", "--usePollingTraps=1")
//@ runDefault("--useWasmIPInt=0", "--forceTrapAwareStackChecks=1")
const MB = 1024 * 1024;
// calls() makes four calls, and loops() goes round three times.
// growByCalls(n) and growByLoop(n) make a list of n structs, with return_call and with loop.
const { calls, loops, growByCalls, growByLoop } = new WebAssembly.Instance(new WebAssembly.Module(Uint8Array.fromHex(
    "0061736d01000000019780808000045f036300007e007e0060017f0060000060027f6300000387808080000601020203010107ac8080800004056361"
    + "6c6c730001056c6f6f707300020b67726f77427943616c6c7300040a67726f7742794c6f6f7000050a8181808000068e808080000020000440200041"
    + "016b10000b0b868080800000410310000b938080800001017f0340200041016a22004103490d000b0b97808080000020000440200041016b20014200"
    + "4200fb000012030b0b8880808000002000d00010030b9c80808000010163000340200142004200fb00002101200041016b22000d000b0b"))).exports;

for (const run of [calls, loops]) {
    fullGC();
    $vm.setHeapSizeLimit(8 * MB, MB, true);
    for (const kept = []; $vm.timesHeapSizeLimitWasReached() < 3;) {
        kept.push({ length: kept.length });
        run();
    }
    if ($vm.timesHeapSizeLimitWasReached(true))
        throw new Error("the embedder could not collect, though script ran");
    $vm.setHeapSizeLimit(0, 0);
}

for (const grow of [growByCalls, growByLoop]) {
    fullGC();
    $vm.setHeapSizeLimit(8 * MB, MB, true);
    grow(4e5);
    if (!$vm.timesHeapSizeLimitWasReached(true))
        throw new Error("the embedder was not called while the list grew");
    $vm.setHeapSizeLimit(0, 0);
}
