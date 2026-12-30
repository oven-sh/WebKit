//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A read that has exited is not megamorphic for that. So it flattens a dictionary, without which it cannot cache a miss.
function get(object)
{
    return object.verbose ?? currentTier();
}
noInline(get);

for (const object of [{ a: 1 }, { b: 1 }, { c: 1 }, { d: 1 }])
    shouldReachTier("get", () => get(object), 1e6);

const dictionary = { };
for (let i = 0; i < 200; ++i)
    dictionary["key" + i] = i;
const isDictionary = () => /Dictionary/.test(describe(dictionary));
assert(isDictionary());
for (let i = 0; i < 1000; ++i)
    get(dictionary);
assert(!requiredTier || !isDictionary(), "the dictionary has not been flattened");
