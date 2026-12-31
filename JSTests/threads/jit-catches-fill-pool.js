//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useJSThreadInlineJoin=0", "--jitMemoryReservationSize=268435456", "--zeroExecutableMemoryOnFree=1")
//@ run("default")
//@ run("root", "-e", "count = 0")
//@ run("before-first-thread", "--fireNoThreadsWatchpointAtStart=0", "-e", "count = 0; isAlone = true")
//@ run("out-of-memory", "-e", "count = 40; overflows = true")
//@ run("ftl", "--useFTLJIT=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "-e", "requiredTier = 3") if $isFTLPlatform
//@ run("large-ramps", "-e", "numberOfParameters = 900")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// No VM and no kind of exit may keep ramps in a pool that is nearly full, even a few each.
requiredTier ||= 2;
globalThis.count ??= 200;
globalThis.overflows ??= false;
globalThis.numberOfParameters ??= 96;

function throwIfLong(string)
{
    if (string.length > 1)
        throw new RangeError;
}
noInline(throwIfLong);
let long = "a";
for (let i = 0; i < 30; ++i)
    long += long;

// The parameters make the ramps large.
const names = Array.from({ length: numberOfParameters }, (_, i) => "a" + i), ones = names.map(() => 1);
const sites = [...Array(12).keys()];
const source = sites.map(site => `try { sink = ${overflows ? `strings[${site}] + strings[${site}]` : `throwIfLong(strings[${site}])`}; } catch { break done; }`).join("\n");
var sink;
const functions = Array.from({ length: Math.ceil(200 / (count || 1)) }, (_, i) => new Function("strings", ...names, `
    done: {
        ${source}
        return currentTier();
    }
    return [${names}].length; // ${i}`));
functions.forEach(func => noInline(func));
const short = sites.map(() => "a");
const call = func => func(short, ...ones);
const warmAll = () => functions.forEach(func => shouldReachTier("it", () => call(func)));
if (!globalThis.isAlone)
    new Thread(() => functions.forEach(call)).join();
warmAll();

function catchAll()
{
    for (const func of functions) {
        for (const site of [...sites, ...sites, ...sites])
            shouldBe(func(short.with(site, long), ...ones), names.length);
    }
}

const state = { missing: count || 1 }, haveAllTaken = new Latch, oneAtATime = new Lock;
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
    // A VM does need room for the ramp that it is on.
    if (numberOfParameters > 96)
        oneAtATime.hold(catchAll);
    else
        catchAll();
});
if (!count)
    work();
Array.from({ length: count }, () => new Thread(work)).forEach(thread => thread.join());
