//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--fireNoThreadsWatchpointAtStart=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Before the first Thread a loop that allocates nothing has no poll. It is terminated all the same, also if a safepoint had been asked for first.
var folded = 1;
const tier = new Int32Array(1);
function read() {
    return folded && currentTier();
}
function spin(step, object) {
    Reflect.set(object, "folded", 2);
    tier[0] = currentTier();
    for (let i = 0; i < 10; i += step) { }
    return currentTier();
}
noInline(read);
noInline(spin);
shouldReachTier("the read", read);
shouldReachTier("the loop", () => spin(1, { }));
tier[0] = -1;
while (tier[0] < 0)
    shouldThrow(() => $vm.callWithTimeLimit(() => spin(0, globalThis), 100), RangeError);
assert(tier[0] >= requiredTier, "it was not compiled");
