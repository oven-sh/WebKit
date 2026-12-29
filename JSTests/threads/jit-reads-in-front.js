//@ slow!
//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/meetings.js", "caller relative");

// See "Reads in front of a strip" in docs/Threads.md. Each value is 0.5 before the change and 1.5 behind it.
const turns = 3, lock = new Lock;
const viewOf = value => new Float64Array(turns).fill(value), listOf = value => Array.from(viewOf(value));
var variable, constant = { }, readConstant, folds = 0;
function nothing() { }
noInline(nothing);

function makeState(rowOf)
{
    const o = { x: 0.5, zero: 0, count: turns - 1, rows: [rowOf(0.5), rowOf(0.5), rowOf(0.5)], flags: new Int32Array(turns), values: [0.5, 0.5, 0.5], alias: null };
    variable = 0.5;
    return [o.alias = o, new Float64Array(2 * turns + 1), turns];
}

function changeAll(o, rowOf)
{
    constant.x = variable = o.x = 1.5;
    for (let i = 0; i < turns; ++i)
        o.rows[i] = rowOf(1.5);
    o.count = turns;
    o.flags.fill(1);
}

function prepareFold()
{
    constant = { ["name" + ++folds]: 0, x: 0.5 };
    readConstant = new Function("constant", `return () => constant.x; // ${folds}`)(constant);
}

function test(name, loop, check, { rowOf = viewOf, change = o => changeAll(o, rowOf), setUp, others = [] } = { })
{
    const make = isForMeeting => { const values = makeState(rowOf); setUp?.(values, isForMeeting); return values; };
    atEachNode(`${name}: ${loop}`, {
        prepare: loop.includes("readConstant") ? prepareFold : undefined,
        make,
        others: others.map(other => () => { const values = make(); other(...values); return values; }),
        use: `use(o, log, n) { const p = o.alias, k = o.zero, flags = o.flags, values = o.values; ${loop} }`,
        change,
        check: (result, o, log) => result === undefined && check(Array.from(log), o),
    });
}

// No place is read older behind newer.
const neverGoesBack = log => log.every((value, i) => value && !(value < log[i - 1]));
const readInTurn = (a, b, more = "") => `for (let i = 0; i < n; ++i) { log[2 * i] = ${a}; ${more} log[2 * i + 1] = ${b}; } log[2 * n] = ${a};`;
function shareRowsOnlyInMeeting([o], isForMeeting)
{
    // A loop exits at a short array that it cannot hold.
    while (o.rows.length < 40)
        o.rows.push(o.rows[1]);
    o.alias = { rows: isForMeeting ? o.rows : o.rows.slice() };
}
for (const [a, b] of [["o.x", "p.x"], ["o.x", "o.alias.x"], ["o.x", "(i & 1 ? o : p).x"], ["variable", "globalThis.variable"]])
    test("alias", readInTurn(a, b), neverGoesBack);
for (const rowOf of [viewOf, listOf]) {
    for (const b of ["p.rows[0][i]", "o.rows[k][i]", "o.rows[i >> 4][i]"])
        test("row", readInTurn("o.rows[0][0]", b), neverGoesBack, { rowOf });
    test("row of another array so far", readInTurn("o.rows[0][0]", "p.rows[i >> 4][i]"), neverGoesBack, { rowOf, setUp: shareRowsOnlyInMeeting });
    test("rows of each turn", `for (let i = 0; i < n; ++i) { const j = i >> 4; log[2 * n] = o.rows[j][0]; log[2 * i] = p.rows[j + k][0]; log[2 * i + 1] = o.rows[j][0]; } log[2 * n] = 2;`, neverGoesBack, { rowOf });
}
test("element", readInTurn("values[0]", "values[i >> 4]"), neverGoesBack, { change(o) { o.values[0] = 1.5; } });
test("object of each turn", readInTurn("o.x", "values[i].x"), neverGoesBack, { setUp([o]) { o.values = [o, o, o]; } });
test("fold", readInTurn("readConstant()", "p.x"), neverGoesBack, { setUp([o]) { o.alias = constant; } });
test("structure", readInTurn("o.x", "1.5 - ('x' in p)"), log => !log.some((value, i) => value === 0.5 && log[i - 1] === 1.5), {
    setUp([o], isForMeeting) { if (!isForMeeting) delete (o.alias = makeState(viewOf)[0]).x; },
    change(o) { delete o.x; },
});
test("exit", readInTurn("o.x", "p.x", "flags[i] = (i + k) * 1 / 1 >> 0; values[i] = 0.5 + (i + k);"), neverGoesBack, { setUp([o], isForMeeting) { o.zero = isForMeeting ? 0x7fffffff : 0; } });

// What a flag announces is seen behind a branch, an index or a select that depends on it, and behind whatever synchronizes.
const hasNoOld = log => !log.includes(0.5), allUp = o => { o.x = 1.5; o.rows.fill(viewOf(1.5)); o.flags.fill(1); o.count = turns; };
for (const data of ["o.x", "o.rows[0][i]"]) {
    for (const body of [
        `const up = flags[i], x = ${data}; if (up) log[i] = x;`,
        `const up = flags[i], x = ${data}; log[i] = up ? x : 0;`,
        `const up = { value: flags[i] }, x = ${data}; if (up.value) log[i] = x;`,
        `const up = flags[i]; log[up] = ${data}; log[0] = 0;`,
        `log[i] = Math.min(2 * flags[i], ${data});`,
        `const up = flags[i]; nothing(); log[i] = up * ${data};`,
        `log[i] = Atomics.load(flags, i) * ${data};`,
        `log[i] = (Atomics.load(o, "count") - 2) * ${data};`,
        `log[i] = lock.hold(() => flags[i]) * ${data};`,
    ])
        test("flag", `for (let i = 0; i < n; ++i) { ${body} }`, hasNoOld, { others: [allUp] });
    test("bound", `for (let i = 0; i < o.count; ++i) log[i] = ${data};`, log => log[turns - 1] !== 0.5);
    test("head", `for (let i = 0, at = 0; i < n; ++i) { log[at] = ${data}; at = o.count; }`, log => log[turns] !== 0.5);
    test("length", `for (let i = 0; i < values.length; ++i) log[i] = ${data};`, log => log[turns - 1] !== 0.5, {
        setUp([o]) { o.values = listOf(0.5); o.values.pop(); },
        change(o) { changeAll(o, viewOf); o.values.push(0.5); },
    });
    test("branch that a speculation has removed", `for (let i = 0; i < n; ++i) { if (typeof values[i] === "number") log[i] = ${data}; }`, log => log[turns - 1] !== 0.5, {
        setUp([o], isForMeeting) { o.values = listOf(0.5); if (isForMeeting) delete o.values[turns - 1]; },
        change(o) { changeAll(o, viewOf); o.values[turns - 1] = 0.5; },
    });
    test("read behind the loop", `let up = 0; for (var i = 0; i < n; ++i) { values[i] = ${data}; up = flags[i]; } i = 0; log[0] = up * ${data};`, hasNoOld);
}
test("read right behind the last of the loop", "let up = 0, i = 0, sum = 0; do { up = flags[i]; sum += variable; } while ((i = i + 1 & 7) !== n); log[0] = up * variable; log[1] = sum;", hasNoOld);
test("fold behind the loop", "let up = 0, i = 0; do { log[1] = 2 + (folded === 'old'); up = flags[i]; } while ((i = i + 1 & 7) !== n); log[0] = up * (1.5 - (folded === 'old'));", hasNoOld);

// Storage and lengths are the current ones: no store is lost, and no read finds what has never been there.
const copy = "for (let i = 0; i < n; ++i) { log[i] = o.rows[0][i]; o.rows[0][i] = 2.5; }", isOldOrGone = log => log.slice(0, turns).every(value => value === 0.5 || isNaN(value));
for (const change of [o => { o.rows[0].push("text"); }, o => { o.rows[0].push(...new Array(100).fill(1.5)); }, o => { o.rows[0][1e6] = 1; }, o => { o.rows.push(...new Array(100).fill(o)); }])
    test(change, copy, (log, o) => log.slice(0, turns).every((value, i) => value === 0.5 && o.rows[0][i] === 2.5), { rowOf: listOf, change });
test("shorter", copy, (log, o) => isOldOrGone(log) && !o.rows[0].includes(0.5), { rowOf: listOf, change(o) { o.rows[0].length = 0; } });
test("detached", copy, isOldOrGone, { change(o) { new Float64Array(o.rows[0].buffer.transfer()).fill(9); } });
test("resized", copy, isOldOrGone, { rowOf: value => new Float64Array(new ArrayBuffer(8 * turns, { maxByteLength: 64 })).fill(value), change(o) { o.rows[0].buffer.resize(0); } });

// A flag that ends the loop is seen, and so is a field that only goes into what is stored.
for (const loop of ["for (; !o.stop && i !== n; i = i + 1 & 0xffff) out[0] = o.x", "for (; i !== n && i !== o.end; i = i + 1 & 0xffff) out[0] = o.rows[0][0]"]) {
    const spin = new Function("o", "out", "n", `const tier = currentTier(); let i = 0; ${loop}; return tier;`);
    noInline(spin);
    const o = { stop: false, end: -1, x: 0.5, rows: [viewOf(0.5)] }, out = new Float64Array(1);
    shouldReachTier(loop, () => spin(o, out, 5));
    out[0] = 0;
    const other = new Thread(() => {
        while (out[0] !== 0.5) { }
        o.rows[0] = viewOf(o.x = 1.5);
        while (out[0] !== 1.5) { }
        o.end = 7;
        o.stop = true;
    });
    spin(o, out, -1);
    other.join();
}
