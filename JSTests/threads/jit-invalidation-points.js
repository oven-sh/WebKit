//@ skip unless $jitTests and supportsJSThreads?
//@ slow!
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", *NO_CJIT_OPTIONS, *WARM_OPTIONS)
//@ run("dfg", "-e", "globalThis.requiredTier=2")
//@ run("ftl", "--useFTLJIT=1", "-e", "globalThis.requiredTier=3") if $isFTLPlatform
//@ run("dfg-patched", "--usePatchedInvalidationPoints=1", "-e", "globalThis.requiredTier=2")
//@ run("ftl-patched", "--usePatchedInvalidationPoints=1", "--useFTLJIT=1", "-e", "globalThis.requiredTier=3") if $isFTLPlatform
load("./resources/meetings.js", "caller relative");

// As atEachNode(), for a change that can be made only once: each place has a realm of its own.
// `use` has the parameter n, which is 0 or 1. What it returns goes to `check` as `result`.
function inNewRealms(name, { setup = "", reset = "", use, change, check })
{
    if (globalThis.only && !name.includes(only))
        return;
    for (let place = 1; ; ++place) {
        const test = createGlobalObject().eval(`(function (currentTier) { // ${place}
            let folded = true, tier = 0;
            ${setup}
            return {
                reset() { ${reset} },
                use: function (n) { if (tier < 0) tier = currentTier(); if (!folded) return; ${use} },
                warm(n) { this.reset(); tier = n - 1; this.use(n); return tier; },
                change() { ${change} },
                check: result => ${check},
            };
        })`)(currentTier);
        noInline(test.use);
        noDFG(test.warm);
        shouldReachTier(name, () => (test.warm(1), test.warm(0)));
        drainMicrotasks();
        test.reset();

        const started = new Latch;
        const changer = new Thread(() => {
            started.open();
            while (!Atomics.load(wordsOfMeeting, request)) { }
            if (Atomics.load(wordsOfMeeting, request) === 1)
                test.change();
            Atomics.store(wordsOfMeeting, request, 0);
        });
        started.wait();
        wordsOfMeeting[countdown] = place;
        const result = test.use(0);
        const placesLeft = Atomics.exchange(wordsOfMeeting, countdown, 0);
        if (placesLeft)
            Atomics.store(wordsOfMeeting, request, 2);
        changer.join();
        drainMicrotasks();
        assert(test.check(result), `${name}: wrong with the change at place ${place}`);
        if (placesLeft)
            return assert(placesLeft < place, `${name}: no meeting`);
    }
}
noDFG(inNewRealms);

// An exit for an unrelated change repeats no effect.
const unrelated = "folded = 1;";
for (const [settle, use] of [["resolve", "promise.then(handler);"], ["resolve", "return promise.then(handler, handler);"], ["reject", "return promise.catch(handler);"]]) {
    inNewRealms(use, {
        setup: "let calls, promise; const handler = () => { ++calls; };",
        reset: `calls = 0; promise = Promise.${settle}(1);`,
        use,
        change: unrelated,
        check: "calls === 1",
    });
}

inNewRealms("two inlined getters of done", {
    setup: `let calls;
        class Result { get value() { return 1; } }
        const iterators = [() => ++calls > 2, () => (calls += 1) >= 3].map(get => ({
            result: Object.defineProperty(new Result, "done", { get }),
            [Symbol.iterator]() { return this; },
            next() { return this.result; },
        }));`,
    reset: "calls = 0;",
    use: "let sum = 0; for (const value of iterators[n]) sum += value; return sum;",
    change: unrelated,
    check: "result === 2 && calls === 3",
});

// What is folded behind the parser has a point too.
for (const [before, read, change] of [
    ["const number = index, early = number.toString();", "number.toString()", "Number.prototype.toString = () => 'new';"],
    ["const early = 0;", "arguments[3]", "Object.prototype[3] = 'new';"],
    ["const early = index;", "arguments[early]", "Object.prototype[3] = 'new';"],
]) {
    inNewRealms(read, {
        setup: "let index = 0, flag;",
        reset: "index = 3; flag = { isUp: true }; flag.isUp = false;",
        use: `${before} const isUp = flag.isUp; return { isUp, value: ${read}, early };`,
        change: `${change} flag.isUp = true;`,
        check: "!result.isUp || result.value === 'new'",
    });
}
