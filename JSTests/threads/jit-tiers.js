//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Every kind of code reaches the required tier on every thread, and uses the VM of the thread that runs it.
// Each of these makes a function that takes the number of its thread, and returns the tier.
const kinds = {
    call: () => () => +currentTier(),
    "missing arguments": () => (id, a, b, c) => c ?? +currentTier(),
    construct() {
        class Base { constructor(id) { this.id = id; this.tier = currentTier(); } }
        class Derived extends Base { }
        return id => {
            const made = new Derived(id);
            shouldBe(made.id, id);
            return made.tier;
        };
    },
    "new closure": () => id => (() => +currentTier())(),
    "tail call"() {
        "use strict";
        const descend = depth => depth ? descend(depth - 1) : +currentTier();
        return () => descend(10);
    },
    "many callees"() {
        const callees = Array.from({ length: 20 }, (_, index) => new Function(`return currentTier() + ${index}`));
        return () => callees.reduce((lowest, callee, index) => Math.min(lowest, callee() - index), 3);
    },
    getter() {
        const object = { get tier() { return +currentTier(); } };
        return () => object.tier;
    },
    "bound function": () => ((a, b) => +currentTier()).bind(null, 1),
    "callback of native code"() {
        const callback = () => +currentTier();
        return () => Math.min(..."aaa".replace(/a/g, callback));
    },
    generator() {
        function* generate(id) { yield id; yield currentTier(); }
        return id => {
            const [first, tier] = generate(id);
            shouldBe(first, id);
            return tier;
        };
    },
    "async function"() {
        async function resume(result) { await 0; result.tier = currentTier(); }
        return () => {
            const result = { };
            resume(result);
            drainMicrotasks();
            return result.tier;
        };
    },
    exception() {
        function raise(id) { throw id; }
        noInline(raise);
        return id => {
            const tier = currentTier();
            try {
                raise(id);
            } catch (thrown) {
                shouldBe(thrown, id);
                return tier;
            }
            throw new Error("nothing was thrown");
        };
    },
    allocation: () => id => {
        let list = null;
        for (let i = 0; i < 20; ++i)
            list = { next: list, array: [id, i + 0.5], closure: () => id, string: "of thread " + id };
        for (; list; list = list.next)
            assert(list.array[0] === id && list.closure() === id && list.string === "of thread " + id);
        return +currentTier();
    },
    // These pass their operands in a scratch buffer.
    spread: () => id => {
        const pair = [id, id], array = [id, ...pair, id];
        array.push(id, id, id);
        assert(Math.min(...array) === id && Math.max(...array) === id);
        return +currentTier();
    },
    "last match": () => id => {
        /(\d+)/.test("thread " + id);
        shouldBe(+RegExp.$1, id);
        return +currentTier();
    },
    "last match in two realms"() {
        const other = createGlobalObject(), matchInOther = other.eval("() => 'other'.replace(/.+/, '')"), subjects = ["ab", "ac"];
        noInline(matchInOther);
        return id => {
            matchInOther();
            /a./.test(subjects[id & 1]);
            shouldBe(other.RegExp.lastMatch, "other");
            shouldBe(RegExp.lastMatch, subjects[id & 1]);
            // The compiler could fold this one.
            matchInOther();
            /b/.test("abc");
            shouldBe(RegExp.lastMatch, "b");
            return +currentTier();
        };
    },
};

// join() would run a Thread that has not started on the joiner's VM.
function onThread(func)
{
    const started = new Latch;
    const thread = new Thread(() => (started.open(), func(1)));
    started.wait();
    thread.join();
}

const placements = {
    "on the main thread, and then on a Thread": run => [run(0), onThread(run)],
    "on a Thread, and then on the main thread": run => [onThread(run), run(0)],
    "on four Threads at once": run => inParallel(4, run),
};

const failures = [];
let copies = 0;
function inEachPlacement(what, source, run)
{
    for (const [where, place] of Object.entries(placements)) {
        const func = (0, eval)(`${source} // ${++copies}`);
        noInline(func);
        try {
            place(id => run(func, id));
        } catch (error) {
            failures.push(`${what}, ${where}: ${error}`);
        }
    }
}

for (const [what, make] of Object.entries(kinds)) {
    inEachPlacement(what, `${make}`.startsWith("(") ? `(${make})()` : `Object.values({ ${make} })[0]()`, (func, id) => {
        shouldReachTier("it", () => func(id), 100000);
        for (let i = 0; i < 1000; ++i)
            checkedTier(func(id));
    });
}

// One call gets there by its loop. The FTL is only entered that way in functions.
const loop = tier => `for (var i = 0, deadline = preciseTime() + 30; currentTier() < ${tier} && (++i & 0xfff || preciseTime() < deadline);) { }`;
inEachPlacement("loop", `() => { ${loop(requiredTier)} return preciseTime() < deadline; }`, func => assert(func(), "it was not entered"));
inEachPlacement("loop of an eval", `() => eval("${loop(Math.min(requiredTier, 2))} preciseTime() < deadline")`, func => assert(func(), "it was not entered"));

// An exit takes the values of its own frame, also those of an object that was never allocated.
inEachPlacement("exit", `(id, operand) => { const sunk = { id, half: id + 0.5 }, sum = operand + 1; return sunk.half - sunk.id === 0.5 && sunk.id === id && sum ? +currentTier() : -1; }`, (func, id) => {
    shouldReachTier("it", () => func(id, 1), 100000);
    for (let i = 0; i < 1000; ++i)
        checkedTier(func(id, [0x7fffffff, 0.5, "a", { }][i >> 8]));
});

inEachPlacement("stack overflow", `(function descend(depth) { return depth ? descend(depth - 1) | 0 : +currentTier(); })`, func => {
    shouldReachTier("it", () => func(10));
    shouldThrow(() => func(-1), RangeError);
});

// While a frame is parked under a cached getter or an inlined next(), a Thread runs the same code on other objects, and collects.
for (const access of ["object.value", "(() => { for (const value of object) return value; })()"]) {
    inEachPlacement(`parked in ${access}`, `(object, id) => { const kept = [id + 0.5], value = ${access}; return value === id && kept[0] === id + 0.5 ? +currentTier() : -1; }`, (func, id) => {
        const make = (result, pause) => ({
            get value() { return pause(), result; },
            [Symbol.iterator]: () => ({ next: () => (pause(), { value: result, done: false }) }),
        });
        let isWarm = false;
        function pause()
        {
            if (!isWarm)
                return;
            onThread(() => {
                for (let i = 0; i < 300; ++i)
                    checkedTier(func(Object.assign(make(i + 0.25, () => { }), { ["p" + i]: i }), i + 0.25));
                edenGC();
                edenGC();
            });
        }
        noInline(pause);
        const object = make(id, pause);
        shouldReachTier("it", () => func(object, id), 100000);
        isWarm = true;
        checkedTier(func(object, id));
    });
}

// A loop that calls nothing stops for a collection, and for a termination.
function spin(turns, stride)
{
    for (let i = 0; i < turns; i += stride) { }
    return +currentTier();
}
noInline(spin);
const warm = [new Latch, new Latch];
const spinners = warm.map(latch => new Thread(() => {
    if (warmUp(() => spin(100, 1)) < requiredTier)
        failures.push("an empty loop was not compiled");
    latch.open();
    spin(1, 0);
}));
warm.forEach(latch => latch.wait());
sleepSeconds(0.01);
// Unlike a collection, this does not give up on a thread.
$vm.withOtherThreadsStopped(() => { });
fullGC();
$vm.terminateThreads();
spinners.forEach(thread => shouldThrow(() => thread.join(), Error));

assert(!failures.length, failures.join("\n"));
