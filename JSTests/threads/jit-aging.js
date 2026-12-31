//@ skip unless $jitTests and $isFTLPlatform and supportsJSThreads?
//@ $agingOptions = ["--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0", "--useFTLJIT=1", "--useConcurrentJIT=0", "--codeBlockAgingLeaseMultiplier=0.0001", "--optimizedCodeAgingQuietSeconds=0.001", "--forceCodeBlockLiveness=1", *WARM_OPTIONS]
//@ run("ftl", *$agingOptions, "-e", "globalThis.requiredTier=3")
//@ run("ftl-verify-gc", *$agingOptions, "--verifyGC=1", "--verifySoloMarking=1", "-e", "globalThis.requiredTier=3")
//@ run("ftl-before-threads", *$agingOptions, "--fireNoThreadsWatchpointAtStart=0", "-e", "globalThis.requiredTier=3")
//@ run("dfg", *$agingOptions, "--thresholdForFTLOptimizeAfterWarmUp=1000000000", "-e", "globalThis.requiredTier=2")
//@ run("copies", *$agingOptions, "--forceCodeBlockLiveness=0", "--thresholdForJITAfterWarmUp=100", "-e", "globalThis.requiredTier=3")
//@ run("copies-verify-gc", *$agingOptions, "--forceCodeBlockLiveness=0", "--thresholdForJITAfterWarmUp=100", "--verifyGC=1", "--verifySoloMarking=1", "-e", "globalThis.requiredTier=3")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

const interpreter = 0;
const baseline = 1;
const dfg = 2;
const ftl = 3;

// Otherwise only optimized code does.
const copiesAge = !jscOptions().forceCodeBlockLiveness;

// So that no caller refers to the code under test.
const call = (func, action) => func(action);
noDFG(call);
noInline(call);

function make() {
    const func = new Function("action", `call(action); return currentTier(); // ${Math.random()}`);
    noInline(func);
    return func;
}

const nothing = () => { };
const here = job => job();
const tierOf = (func, action = nothing) => call(func, action);
const hasCode = func => $vm.profilesFor(func) !== undefined;
const heat = func => shouldReachTier("the function", () => tierOf(func));

// The first collection notes what has run. Code is old once the heap's coarse clock has moved on, which nothing announces.
function letTimePass(seconds, { collect = idleFullGC, between = nothing } = { }) {
    collect();
    between();
    sleepSeconds(seconds);
    collect();
}

// The clock may not have moved on yet, and a carrier that is sweeping counts as active.
function eventually(what, attempt) {
    for (let seconds = 0.01; !attempt(seconds); seconds *= 2)
        assert(seconds < 5, what);
}

// Calls body(run, post), which hand jobs to one Thread. That sleeps or spins between them. run() waits for the result,
// and for the Thread to sleep: one that is still on its way there at a collection is active at the next.
function withThread(body, { spins = false } = { }) {
    const box = { job: null }, bell = new Int32Array(new SharedArrayBuffer(4));
    const serve = () => {
        for (let job; (job = Atomics.exchange(box, "job", null)) !== "return";) {
            if (job)
                job(serve);
            else if (!spins && !Atomics.exchange(bell, 0, 0))
                Atomics.wait(bell, 0, 0);
        }
    };
    const post = job => {
        while (Atomics.compareExchange(box, "job", null, job) !== null) { }
        Atomics.store(bell, 0, 1);
        Atomics.notify(bell, 0);
    };
    const run = job => {
        const done = new Latch;
        let outcome;
        post(() => {
            try {
                const value = job();
                outcome = () => value;
            } catch (error) {
                outcome = () => { throw error; };
            }
            done.open();
        });
        done.wait();
        while (!spins && !waiterListSize(bell, 0)) { }
        return outcome();
    };
    const thread = new Thread(serve);
    try {
        return body(run, post);
    } finally {
        post("return");
        thread.join();
    }
}

// Unused code goes, and is compiled again without a penalty.
function agesOut(run) {
    const func = make();
    eventually("unused code stays", seconds => {
        run(() => heat(func));
        letTimePass(seconds);
        return copiesAge ? !hasCode(func) : run(() => tierOf(func)) === baseline;
    });
    shouldBe(run(() => reoptimizationRetryCount(func)), 0);
    run(() => heat(func));
}
agesOut(here);
withThread(agesOut);

function makeShared(runFirst, runSecond) {
    const func = make();
    runSecond(() => tierOf(func));
    runFirst(() => heat(func));
    runSecond(() => heat(func));
    assert(runSecond(() => $vm.runsTakenCode(func)));
    return func;
}

withThread(run => eventually("unused shared code stays", seconds => {
    const func = makeShared(run, here);
    // Long enough for the carrier to wake up and sweep.
    letTimePass(seconds + 0.08);
    return copiesAge ? !hasCode(func) : tierOf(func) === baseline && run(() => tierOf(func)) === baseline;
}));

// A VM that has lost its optimized code to age is not taken to have run its Baseline code.
for (const runsIt of copiesAge ? [false, true] : []) {
    withThread(run => eventually("a copy stays behind its aged code", seconds => {
        const func = makeShared(run, here);
        fullGC();
        sleepSeconds(seconds);
        run(() => tierOf(func));
        let hasRun;
        letTimePass(seconds, { between: () => hasRun = runsIt && tierOf(func) === baseline });
        assert(!hasRun || hasCode(func), "code that has run is gone");
        return runsIt ? hasRun : !hasCode(func);
    }));
}

// A VM that leaves shared code takes nothing from one that waits inside of it, and can come back.
withThread((run, post) => eventually("an unused instance stays", seconds => {
    const func = makeShared(run, here);
    let tierBehindWait;
    post(serve => { tierBehindWait = tierOf(func, serve); });
    run(nothing);
    letTimePass(seconds);
    post("return");
    shouldBe(run(() => tierBehindWait), requiredTier);
    const hasAged = tierOf(func) === baseline;
    shouldReachTier("the function, again", () => {
        const tier = tierOf(func);
        assert(tier === baseline || $vm.runsTakenCode(func), "the code was compiled again");
        return tier;
    });
    return hasAged;
}));

// Code that a Thread uses now and then stays, also if that allocates nothing and the VM of the original is idle.
for (const spins of [false, true]) {
    withThread(run => {
        const func = makeShared(here, run);
        const use = () => shouldBe(run(() => tierOf(func)), requiredTier);
        letTimePass(0.01, { between: use });
        use();
    }, { spins });
}

// A caller that stays has its call unlinked, on each VM.
for (const tier of copiesAge ? [interpreter, baseline, dfg] : []) {
    withThread(run => eventually("a linked callee stays", seconds => {
        const func = make();
        const caller = new Function("func", `return func && func(nothing); // ${Math.random()}`);
        noDFG(caller);
        const onBoth = job => [job(), run(job)];
        onBoth(() => {
            while (caller(func) < tier) { }
            shouldBe(caller(func), tier);
        });
        letTimePass(seconds, { between: () => onBoth(() => caller(null)) });
        if (hasCode(func))
            return false;
        assert(hasCode(caller));
        onBoth(() => assert(caller(func) <= baseline && hasCode(func)));
        return true;
    }));
}

// FTL code has no counter, so it only goes when the embedder is idle.
if (requiredTier === ftl) {
    withThread(run => {
        const func = make();
        run(() => heat(func));
        letTimePass(0.01, { collect: fullGC });
        shouldBe(run(() => tierOf(func)), ftl);
    });
}
