//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// The thunk returns in three places: with a value, with undefined, and without an entry. Each has to work where return addresses are signed.
function read(object, expected)
{
    shouldBe(object.value, expected);
    return currentTier();
}
noInline(read);

const objects = Array.from({ length: 40 }, (_, i) => i & 1 ? { ["name" + i]: 0, value: i } : { ["name" + i]: 0 });
const readAll = () => Math.min(...objects.map((object, i) => read(object, i & 1 ? i : undefined)));
shouldReachTier("read", readAll);
readAll();
read({ unknown: 0, value: 1 }, 1);
