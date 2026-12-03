//@ skip if $memoryLimited
//@ runDefault
//@ runDefault("--useJIT=0")
//@ runDefault("--usePollingTraps=1")
//@ runDefault("--useConcurrentGC=0")
const MB = 1024 * 1024;

function fill(make) {
    $vm.setHeapSizeLimit(24 * MB, 2 * MB);
    const kept = [];
    while ($vm.heapSizeLimit()) {
        kept.push(make(kept.length));
        if (kept.length > 5e6)
            throw new Error("the limit was not reached");
    }
    return kept.length;
}

fill(i => ({ i }));
fullGC();
if (fill(i => "x".repeat(4096 + i).toUpperCase()) > 24 * MB / 4096)
    throw new Error("the characters of strings count");
fullGC();

$vm.setHeapSizeLimit(24 * MB, 2 * MB);
const buffers = [];
for (let i = 0; i < 64; ++i)
    buffers.push(new ArrayBuffer(MB));
let garbage;
for (let i = 0; i < 3e6; ++i)
    garbage = { i, garbage: i % 1000 ? garbage : null };
fullGC();
(() => { })();
if (!$vm.heapSizeLimit())
    throw new Error("neither garbage nor the contents of buffers count");
