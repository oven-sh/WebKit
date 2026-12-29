//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A VM that takes another's optimized code for hold() may never have seen its callback return. It can still inline hold().
const lock = new Lock, state = new Int32Array(new SharedArrayBuffer(8));
const [fails, isWarm] = [0, 1];
function callback() {
    if (state[fails])
        throw 0;
    return 1;
}
noInline(callback);

const hasCode = () => requiredTier < 2 || /(DFG|FTL)Function/.test($vm.codeBlockFor(Lock.prototype.hold));
function holdUntilOptimized() {
    const deadline = preciseTime() + 60;
    do {
        assert(preciseTime() < deadline, "hold() was not optimized");
        try {
            lock.hold(callback);
        } catch { }
    } while (!hasCode());
}
noInline(holdUntilOptimized);
noDFG(holdUntilOptimized);

// join() would run a Thread that has not started on this VM.
const other = new Thread(() => {
    try {
        holdUntilOptimized();
    } finally {
        Atomics.store(state, isWarm, 1);
        Atomics.notify(state, isWarm);
    }
});
Atomics.wait(state, isWarm, 0);
other.join();
state[fails] = 1;
holdUntilOptimized();
state[fails] = 0;

function outer() {
    lock.hold(callback);
    return currentTier();
}
noInline(outer);
for (let i = 0; i < 300000; ++i)
    outer();
assert(reoptimizationRetryCount(outer) <= 2, "it exits over and over");
shouldReachTier("the caller", outer);
