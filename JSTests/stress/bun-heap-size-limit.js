//@ runDefault
//@ runDefault("--useJIT=0")
//@ runDefault("--usePollingTraps=1")
//@ runDefault("--useConcurrentGC=0")
const MB = 1024 * 1024;

function fill(make) {
    $vm.setHeapSizeLimit(8 * MB, MB);
    const kept = [];
    while ($vm.heapSizeLimit()) {
        kept.push(make(kept.length));
        if (kept.length > 5e6)
            throw new Error("the limit was not reached");
    }
    // A pending compilation of this loop holds the array.
    const count = kept.length;
    kept.length = 0;
    return count;
}

fill(i => ({ i }));
fullGC();
if (fill(i => "x".repeat(4096 + i).toUpperCase()) > 8 * MB / 4096)
    throw new Error("the characters of strings count");
fullGC();

$vm.setHeapSizeLimit(8 * MB, MB);
const buffers = [];
for (let i = 0; i < 24; ++i)
    buffers.push(new ArrayBuffer(MB));
let garbage;
for (let i = 0; i < 5e5; ++i)
    garbage = { i, garbage: i % 1000 ? garbage : null };
fullGC();
(() => { })();
if (!$vm.heapSizeLimit())
    throw new Error("neither garbage nor the contents of buffers count");

$vm.setHeapSizeLimit(8 * MB, MB, true);
for (const kept = []; !$vm.heapSizeLimitReachedCount();)
    kept.push({ length: kept.length });
if ($vm.heapSizeLimitReachedCount() !== 1)
    throw new Error(`the embedder was called ${$vm.heapSizeLimitReachedCount()} times in a row`);
$vm.setHeapSizeLimit(0, 0);
