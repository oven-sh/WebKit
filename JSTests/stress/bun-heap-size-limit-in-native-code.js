//@ runDefault("--useConcurrentGC=0")
//@ runDefault("--useJIT=0")
const MB = 1024 * 1024;
const text = "[" + "{},".repeat(2e5) + "1]";
text.charCodeAt(0);
fullGC();
const sizeBefore = gcHeapSize();

$vm.setHeapSizeLimit(sizeBefore + 2 * MB, MB, true);
const before = $vm.markingVersion();
const kept = JSON.parse(text);
const collections = $vm.markingVersion() - before;
// No trap check of the script is between these calls.
if ($vm.timesHeapSizeLimitWasReached())
    throw new Error("the embedder was called from an allocation");
(() => { })();
if ($vm.timesHeapSizeLimitWasReached() !== 1)
    throw new Error("the limit was not reached");
$vm.setHeapSizeLimit(0, 0);

fullGC();
const smallSteps = (gcHeapSize() - sizeBefore) / (128 * 1024);
if (collections > smallSteps / 4)
    throw new Error(`${collections} full collections in one call, for ${smallSteps} small steps`);
