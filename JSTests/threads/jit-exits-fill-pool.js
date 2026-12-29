//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useJSThreadInlineJoin=0", "--jitMemoryReservationSize=268435456")
//@ run("default")
//@ run("code-for-each-vm", "--useSharedOptimizedCode=0")
//@ run("ftl", "--useFTLJIT=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "-e", "requiredTier = 3") if $isFTLPlatform
//@ run("ftl-code-for-each-vm", "--useSharedOptimizedCode=0", "--useFTLJIT=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "-e", "requiredTier = 3") if $isFTLPlatform
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// All VMs have the code before any exits. Together their ramps are larger than what is left of the pool.
requiredTier ||= 2;
const count = 48, names = Array.from({ length: 20 }, (_, i) => "a" + i);
const functions = Array.from({ length: 10 }, (_, i) => new Function(...names, `return ${names.map(name => `(${name} - 1)`).join(" + ")} + currentTier(); // ${i}`));
functions.forEach(func => noInline(func));
const call = func => func(...names.map(() => 1));
const warmAll = () => functions.forEach(func => shouldReachTier("it", () => call(func)));
new Thread(() => functions.forEach(call)).join();
warmAll();

const state = { missing: count }, haveAllTaken = new Latch;
// Under a native frame, so that each keeps a VM of its own.
const work = () => JSON.parse("0", () => {
    try {
        warmAll();
    } finally {
        if (Atomics.sub(state, "missing", 1) === 1) {
            $vm.fillExecutablePool();
            haveAllTaken.open();
        }
    }
    haveAllTaken.wait();
    for (const func of functions) {
        for (const odd of names)
            checkedTier(func(...names.map(name => name === odd ? "1" : 1)));
    }
});
Array.from({ length: count }, () => new Thread(work)).forEach(thread => thread.join());
