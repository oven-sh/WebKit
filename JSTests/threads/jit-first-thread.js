//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--fireNoThreadsWatchpointAtStart=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// The first Thread starts under a frame that was compiled for none. Each way has a VM of its own, since that happens once.
const ways = {
    "a call": "start()",
    "two inlined calls": "inlined()",
    "a getter": "subjects.getter.x",
    "a setter": "subjects.setter.x = 1",
    "a conversion": "+subjects.convertible",
    "a trap": "subjects.proxy.x",
    "a callback of a builtin": "subjects.one.forEach(start)",
    "a comparator": "[2, 1].sort(start)",
    "a replacer": "'a'.replace(/a/g, start)",
    "a generator": "subjects.generator.next()",
    "a spread": "Math.max(...subjects.iterable)",
    "a throw": "try { startAndThrow(); } catch { }",
    "a setter under push()": "subjects.intercepted.length = 0; subjects.intercepted.push(1, 2)",
    "a loop that it has entered": "for (let i = 0; i < state.turns; ++i) if (i % 1000 === 999 || i === state.turns - 1) start(i !== state.turns - 1)",
    "recursion": "if (depth < 3) hot(state, depth + 1); else start()",
};

function scenario(statement) {
    const makeState = turns => ({ turns, list: [], regExp: /a/g, stop: turns < 10, isStarted: false, rounds: 0, tierBefore: 0, tierBehind: 0 });
    let real = null, other = null;
    // It is run before and behind the start, by both threads.
    const work = `
        for (let i = 0; i < state.turns; ++i) {
            state.list.push(i);
            state.regExp.lastIndex = depth;
            assert(state.regExp.lastIndex === depth);
        }
        Atomics.add(state, "rounds", 1);`;
    globalThis.start = isTooEarly => {
        if (real && isTooEarly !== true && !other) {
            other = new Thread(() => {
                real.isStarted = true;
                try {
                    new Function("state", "depth", work)(real, 10);
                } finally {
                    real.stop = true;
                }
            });
            while (!Atomics.load(real, "isStarted")) { }
        }
        return 0;
    };
    const inner = () => start() + 1;
    globalThis.inlined = () => inner() + 1;
    globalThis.startAndThrow = () => { throw start(); };
    noInline(start);
    noDFG(start);
    globalThis.subjects = {
        getter: { get x() { return start(); } },
        setter: { set x(value) { start(); } },
        convertible: { valueOf: start },
        proxy: new Proxy({ }, { get: start }),
        one: [1],
        generator: (function* () { for (;;) yield start(); })(),
        iterable: { *[Symbol.iterator]() { yield start(); } },
        intercepted: statement.includes("intercepted") && Object.setPrototypeOf([], Object.create(Array.prototype, { 0: { set: start } })),
    };
    globalThis.hot = new Function("state", "depth", `
        if (!depth)
            state.tierBefore = currentTier();
        ${statement};
        state.tierBehind = currentTier();
        ${work}
        for (let i = 0; i < 2 || !state.stop; i = i + 1 & 3 | i & 2) { }
        return state.tierBehind;`);
    noInline(hot);
    const rehearse = () => hot(makeState(3), 0);
    for (let i = 0; i < 20; ++i)
        rehearse();
    shouldReachTier(statement, rehearse);

    // Others are being compiled.
    const busy = Array.from({ length: 20 }, (_, i) => new Function("list", `for (let i = 0; i < 200; ++i) list[i & 1] += ${i}; return currentTier();`));
    busy.forEach(func => (noInline(func), func([0, 0]), func([0, 0])));

    shouldReachTier(statement, rehearse);
    const retries = [hot, ...busy].map(func => reoptimizationRetryCount(func)).join();
    real = makeState(20000);
    hot(real, 0);
    other.join();
    shouldBe(real.list.length, real.rounds * real.turns);
    assert(real.tierBefore >= requiredTier, "it was not compiled");
    assert(real.tierBehind < 2, "the frame went on");
    shouldBe([hot, ...busy].map(func => reoptimizationRetryCount(func)).join(), retries);

    shouldReachTier(`${statement}, again`, rehearse);
    busy.forEach(func => shouldReachTier("a function whose plan was cancelled", () => func([0, 0])));
}

const failures = [];
for (const [name, statement] of Object.entries(ways)) {
    $.agent.start(`
        globalThis.requiredTier = ${requiredTier};
        try {
            ${[assert, shouldBe].join("\n")}
            Object.assign(globalThis, { assert, shouldBe });
            loadString(${JSON.stringify(readFile("./resources/tiers.js", "caller relative"))});
            (${scenario})(${JSON.stringify(statement)});
            $.agent.report("");
        } catch (error) {
            $.agent.report(error + " " + error.stack);
        }`);
    let report;
    while ((report = $.agent.getReport()) === null)
        $.agent.sleep(1);
    if (report)
        failures.push(`${name}: ${report}`);
}
shouldBe(failures.join("\n"), "");
