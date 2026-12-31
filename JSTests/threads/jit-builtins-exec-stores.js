//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--contendedWritesToStripeMap=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// What exec() stores in optimized code is there for all threads, so it outlasts the thread's own value. Also while lastIndex is striped.
const toSynchronize = new Int32Array(new SharedArrayBuffer(4));
function exec(regExp, subject) {
    shouldBe(regExp.exec(subject)[0].at(-1), "a");
    return currentTier() >= requiredTier;
}
noInline(exec);

const isStriped = $vm.lastIndexMayBeStriped;

// With this option it is striped when a thread finds its own value overwritten. Nothing here synchronizes, which would end that value.
function stripe(regExp) {
    const state = new Int32Array(new SharedArrayBuffer(4));
    const other = new Thread(() => {
        while (state[0] !== 1) { }
        regExp.lastIndex = 2;
        Atomics.store(state, 0, 2);
    });
    regExp.lastIndex = 1;
    state[0] = 1;
    while (state[0] !== 2) { }
    // This stores 0. An assignment would hold the lock, under which nothing is striped.
    regExp.test("");
    other.join();
}

new Thread(() => { }).join();
for (const regExp of [/a/g, /x*a/y]) {
    const step = i => {
        regExp.lastIndex = i & 1;
        const isInTier = exec(regExp, i & 2 ? "xxxa" : "xxa");
        Atomics.load(toSynchronize, 0);
        shouldBe(regExp.lastIndex, i & 2 ? 4 : 3);
        return isInTier;
    };
    raceOptimized(200, step);
    shouldBe(isStriped(regExp), false);
    if (!jscOptions().useDFGJIT)
        continue;

    // A collection ends the stripes, and so do many stores by one thread. Only steps that have had them throughout count.
    raceOptimized(200, i => {
        for (let attempts = 0; !isStriped(regExp); stripe(regExp))
            assert(++attempts <= 20, "lastIndex is never striped");
        return step(i) && isStriped(regExp);
    });
}
