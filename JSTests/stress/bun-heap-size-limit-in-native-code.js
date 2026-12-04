//@ runDefault("--useConcurrentGC=0")
//@ runDefault("--useConcurrentGC=0", "--useJIT=0")
const MB = 1024 * 1024;
const text = "[" + "{},".repeat(1e6) + "1]";
text.charCodeAt(0);
fullGC();

$vm.setHeapSizeLimit(8 * MB, MB, true);
const before = $vm.markingVersion();
const kept = JSON.parse(text);
const collections = $vm.markingVersion() - before;
(() => { })();
if (!$vm.timesHeapSizeLimitWasReached())
    throw new Error("the limit was not reached");
if (collections > 40)
    throw new Error(`${collections} full collections in one call`);
