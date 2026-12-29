//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/tiers.js", "caller relative");

// Each test is run on each kind of place. Its two loops run on two threads, in batches, until both have finished some in the required tier.
// A and B are places that start at zero, and ALIAS is A by a way that the compiler cannot see through. i counts the turns of all batches from one.
const { batches = 10, only = /./, verbose = false, secondsToNotice = 60 } = globalThis.hotRaceOptions ?? { };

const withAlias = (make, a, b) => ({ script: `const shared = ${make}`, A: `x${a}`, B: `x${b}`, ALIAS: `y${a}` });
const places = {
    "inline property": withAlias("{ a: 0, b: 0 }", ".a", ".b"),
    "out-of-line property": withAlias("Object.assign([], { a: 0, b: 0 })", ".a", ".b"),
    "property of a dictionary": withAlias("$vm.toUncacheableDictionary({ a: 0, b: 0 })", ".a", ".b"),
    "property of a prototype": { script: "const base = { a: 0, b: 0 }, shared = Object.create(base)", A: "base.a", B: "base.b", ALIAS: "y.a" },
    "private field": withAlias("new (class { #a = 0; b = 0; get a() { return this.#a; } set a(a) { this.#a = a; } })", ".a", ".b"),
    "int32 element": withAlias("Array.of(0, 0)", "[0]", "[1]"),
    "double element": withAlias("Array.of(0, 0, 0.5)", "[0]", "[1]"),
    "contiguous element": withAlias("Array.of(0, 0, null)", "[0]", "[1]"),
    "entry of a Map": withAlias("{ map: new Map([[1, 0]]), b: 0, get a() { return this.map.get(1); }, set a(a) { this.map.set(1, a); } }", ".a", ".b"),
    "global variable": { script: "var a = 0, b = 0, shared = globalThis", A: "a", B: "b", ALIAS: "y.a" },
    "global lexical variable": { script: "let a = 0, b = 0, shared = () => a", A: "a", B: "b", ALIAS: "y()" },
    "closure variable": withAlias("[0, 0].map(a => ({ b: 0, get a() { return a; }, set a(value) { a = value; } }))[1]", ".a", ".b"),
};

const tests = {
    // Neither may a load be hoisted out of its loop, nor a store be put off.
    "stop flags": { turns: 5, loops: ["A = i; while (B !== i) { }", "while (A !== i) { } B = i;"] },
    "stop flag around work": { turns: 5, loops: ["A = i; do { for (let k = 0; k < 3; ++k) own ^= k; } while (B !== i);", "for (;;) { B = A; if (B === i) break; }"] },
    // The call keeps the three loads in the loop.
    "no older value after a newer": { loops: ["A = i; currentTier();", "currentTier(); const first = A, second = ALIAS, third = A; wrong |= own > first | first > second | second > third; own = third;"] },
    "no store is left out as a repetition": { loops: ["A = -i;", "A = 1; const between = ALIAS; A = 1; currentTier(); wrong |= between < 0 & A === between;"] },
    "no store of an old value": { loops: ["wrong |= A !== i - 1; A = i;", "if (A < 0) A = 0; B = i;"] },
};

const atomicPlaces = { "a typed array": ["words, 0", "words, 32"], "a property": ["fields, 'first'", "fields, 'second'"], "an element": ["elements, 0", "elements, 1"] };
for (const [name, [first]] of Object.entries(atomicPlaces)) {
    tests[`publication by Atomics on ${name}`] = { loops: [`A = i; Atomics.store(${first}, i);`, `own ^= A; const published = Atomics.load(${first}); wrong |= A < published;`] };
    const increment = `while (Atomics.compareExchange(${first}, 0, 1)) { } A++; Atomics.store(${first}, 0);`;
    tests[`a spin lock in ${name}`] = { loops: [increment, increment], total: "A" };
}
tests["a Lock"] = { loops: Array(2).fill("own ^= A; lock.hold(() => { wrong |= A++ !== B++; innerTier = currentTier(); });"), total: "A" };
tests["a Condition"] = { turns: 5, loops: ["A !== B", "A === B"].map((mustWait, index) => `lock.hold(() => { while (${mustWait}) condition.wait(lock); ${"AB"[index]}++; condition.notifyAll(); innerTier = currentTier(); });`), total: "A + B" };

// A plain store orders nothing, so a reader may find a field unset. It may never find what was in that memory before.
for (const [make, read] of [["{ i }", ".i"], ["new Wide(i)", ".p11"], ["[i, 0.5]", "[0]"], ["[...[i, null]]", "[0]"], ["(value => () => value)(i)", "()"], ["new Number(i)", ".valueOf()"]])
    tests[`racy publication of ${make}`] = { loops: [`A = ${make};`, `const object = A, value = object ? object${read} : undefined; if (value !== undefined) { wrong |= !(value >= own && value >= start - 1 && value < end); own = value; }`], every: 4 };

const races = Object.entries(tests).flatMap(([name, test], testIndex) => Object.entries(places)
    .filter((_, index) => !((index + testIndex) % (test.every ?? 1)))
    .map(([placeName, place]) => [`${name} | ${placeName}`, test, place]));

for (const [name, [first, second]] of Object.entries(atomicPlaces)) {
    const add = (test, what) => races.push([`${what} | ${name}`, test, places["inline property"]]);
    add({ loops: Array(2).fill(`Atomics.add(${first}, 1);`), total: `Atomics.load(${first})` }, "Atomics.add()");
    // Both get in if a load passes a store.
    const enter = (mine, theirs, id) => `Atomics.store(${mine}, 1); if (!Atomics.load(${theirs})) { A = ${id}; for (let k = 0; k < 4; ++k) wrong |= Atomics.load(x, "a") !== ${id}; } Atomics.store(${mine}, 0);`;
    add({ loops: [enter(first, second, 1), enter(second, first, 2)] }, "sequential consistency");
}

function run(description, { loops, turns = 1000, total }, place)
{
    const fill = text => text.replace(/\b(A|B|ALIAS)\b/g, name => place[name]);
    const code = createGlobalObject().loadString(`${place.script};
        const currentTier = $vm.currentTier, lock = new Lock, condition = new Condition;
        const words = new Int32Array(new SharedArrayBuffer(256)), fields = { first: 0, second: 0 }, elements = Array.of(0, 0);
        class Wide extends Array { constructor(i) { super(); ${Array.from({ length: 12 }, (_, index) => `this.p${index} = i;`).join(" ")} } }
        ({ shared, total: x => ${fill(total ?? "0")}, loops: [${loops.map(loop => `function hot(x, y, start, end) {
            let wrong = 0, own = 0, innerTier = 3;
            for (let i = start; i < end; ++i) { ${fill(loop)} }
            return { wrong, own, tier: Math.min(currentTier(), innerTier) };
        }`)}] })`);
    code.loops.forEach(loop => noInline(loop));

    const state = { started: 0, awake: 0, finished: 0 };
    const results = [];
    let isOver = false, failure;
    const threads = code.loops.map((loop, index) => new Thread(() => {
        for (let batch = 0; ; ++batch) {
            while (Atomics.load(state, "started") === batch)
                Atomics.wait(state, "started", batch);
            if (isOver)
                return;
            // A batch is shorter than it takes to wake a thread. The wait is bounded for machines with few cores.
            Atomics.add(state, "awake", 1);
            for (let spins = 0; Atomics.load(state, "awake") & 1 && spins < 5000; ++spins) { }
            results[index] = loop(code.shared, code.shared, batch * turns + 1, (batch + 1) * turns + 1);
            Atomics.add(state, "finished", 1);
            Atomics.notify(state, "finished");
        }
    }));
    function start()
    {
        Atomics.add(state, "started", 1);
        Atomics.notify(state, "started");
    }
    function runBatch()
    {
        start();
        for (let finished; (finished = Atomics.load(state, "finished")) < state.started * 2;) {
            if (Atomics.wait(state, "finished", finished, secondsToNotice * 1000) === "timed-out") {
                printErr(`a loop did not end: ${description}`);
                $vm.abort();
            }
        }
        if (results.some(result => result.wrong))
            failure = "got a value that it must not";
        return Math.min(...results.map(result => result.tier));
    }

    const tier = warmUp(runBatch, 500000 / turns);
    for (let i = 0; i < batches; ++i)
        runBatch();
    if (total && code.total(code.shared) !== state.started * turns * 2)
        failure = "a write was lost";
    isOver = true;
    start();
    threads.forEach(thread => thread.join());
    return failure ?? (tier < requiredTier ? `stayed in the ${tierNames[tier]}` : undefined);
}

const failures = races.filter(([description]) => only.test(description)).flatMap(([description, test, place]) => {
    if (verbose)
        printErr(description);
    const failure = run(description, test, place);
    return failure ? [`${failure}: ${description}`] : [];
});
if (failures.length)
    throw new Error(`${failures.length} races failed:\n${failures.join("\n")}`);
