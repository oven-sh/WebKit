//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// A search that is neither global nor sticky only converts lastIndex. That is still the thread's own, and so is one that is read next to the search.
const many = Array.from({ length: 600 }, () => /a/g);
for (const search of ["r.test(s)", "r.exec(s)", "s.match(r)", "s.replace(r, '')"]) {
    const regExp = /a(b)/;
    const run = new Function("R", `const r = R; return (s, out) => { out.found = ${search}; out.lastIndex = r.lastIndex; return currentTier() >= requiredTier; }`)(regExp);
    noInline(run);

    // Nothing here synchronizes, which would end the thread's own values.
    const state = new Int32Array(new SharedArrayBuffer(8)), out = { };
    const waitFor = (index, value) => {
        while (state[index] !== value) { }
    };
    const other = new Thread(() => {
        for (const turn of [1, 2]) {
            waitFor(0, turn);
            regExp.lastIndex = 100;
            Atomics.store(state, 1, turn);
        }
    });
    const storeAndLose = (turn, value) => {
        regExp.lastIndex = value;
        for (const each of many)
            each.lastIndex = turn;
        state[0] = turn;
        waitFor(1, turn);
    };

    while (!run("xab", out)) { }
    storeAndLose(1, 7);
    run("xab", out);
    const own = out.lastIndex;
    let conversions = 0;
    storeAndLose(2, { valueOf: () => ++conversions });
    run("xab", out);
    other.join();
    shouldBe(`${search} ${own} ${conversions} ${!!out.found}`, `${search} 7 1 true`);
}
