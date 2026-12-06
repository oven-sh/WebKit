//@ runDefault("--useDFGJIT=0")
//@ runDefault("--useJIT=0")
const MB = 1024 * 1024;
function nothing() { }
nothing();

for (let i = 0; i < 5; ++i) {
    fullGC();
    $vm.setHeapSizeLimit(8 * MB, 0, true);
    // More to mark than the first pause has time for.
    let list = null;
    for (let j = 0; j < 3e4; ++j)
        list = { list };
    const first = new Array(2 * MB).fill(0);
    const second = new Array(MB / 8).fill(0);
    nothing();
    if (!$vm.timesHeapSizeLimitWasReached())
        throw new Error("the limit was not reached");
    $vm.setHeapSizeLimit(0, 0);
}

for (let i = 0; i < 5; ++i) {
    fullGC();
    $vm.setHeapSizeLimit(8 * MB, 0, true);
    const warm = new Array(1);
    const only = new Array(2 * MB);
    nothing();
    if (!$vm.timesHeapSizeLimitWasReached())
        throw new Error("the last allocation did not count");
    $vm.setHeapSizeLimit(0, 0);
}

fullGC();
$vm.setHeapSizeLimit(8 * MB, 0, true);
const before = $vm.markingVersion();
for (let i = 0; i < 20; ++i) {
    new ArrayBuffer(16 * MB);
    nothing();
}
const withLimit = $vm.markingVersion() - before;
if ($vm.timesHeapSizeLimitWasReached() || withLimit > 10)
    throw new Error(`the contents of buffers count: ${withLimit} full collections`);
$vm.setHeapSizeLimit(0, 0);
