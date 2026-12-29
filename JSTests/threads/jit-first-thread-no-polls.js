//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--fireNoThreadsWatchpointAtStart=0", "--watchdog=1000", "--watchdog-exception-ok")
load("./resources/tiers.js", "caller relative");

// Before the first Thread a loop has no poll. It is terminated all the same, also if a safepoint had been asked for first.
var folded = 1;
function read() {
    return folded && currentTier();
}
function spin(step, object) {
    Reflect.set(object, "folded", 2);
    for (let i = 0; i < 10; i += step) { }
    return currentTier();
}
noInline(read);
noInline(spin);
shouldReachTier("the read", read);
shouldReachTier("the loop", () => spin(1, { }));
spin(0, globalThis);
