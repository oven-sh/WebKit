//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", *NO_CJIT_OPTIONS, *WARM_OPTIONS)
//@ run("dfg", "-e", "globalThis.requiredTier=2")
//@ run("ftl", "--useFTLJIT=1", "-e", "globalThis.requiredTier=3") if $isFTLPlatform
load("./resources/meetings.js", "caller relative");

shouldThrow(() => $vm.meetBetweenNodes(new Int32Array(2)), TypeError);

const changed = new Int32Array(new SharedArrayBuffer(4));
let tier;
function use()
{
    tier = currentTier();
    return Atomics.load(changed, 0);
}
noInline(use);

// The change takes longer than a meeting waits by default. A stop ends a meeting early, and the first run of the changer can need one.
wordsOfMeeting[patience] = 60000;
let hasWaited = false;
for (let i = 0; i < 5 && !hasWaited; ++i) {
    shouldReachTier("use", () => (use(), tier));
    changed[0] = 0;
    const started = new Latch;
    const changer = new Thread(() => {
        started.open();
        while (!Atomics.load(wordsOfMeeting, request)) { }
        Atomics.wait(changed, 0, 0, 60);
        Atomics.store(changed, 0, 1);
        Atomics.store(wordsOfMeeting, request, 0);
    });
    started.wait();
    wordsOfMeeting[countdown] = 1;
    hasWaited = !!use();
    if (Atomics.exchange(wordsOfMeeting, countdown, 0))
        Atomics.store(wordsOfMeeting, request, 2);
    changer.join();
}
assert(hasWaited, "no meeting lasted until the change");
