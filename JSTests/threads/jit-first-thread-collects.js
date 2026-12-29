//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--fireNoThreadsWatchpointAtStart=0", "--gcMaxHeapSize=4000000")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Code from before the first Thread lets the collector run, even if it only allocates under a lock.
const state = { array: [], sink: null };
const steps = {
    "concat()": "state.sink = state.array.concat(state.array)",
    "toSpliced()": "state.sink = state.array.toSpliced(0, 1)",
};
const repeaters = {
    "a loop": step => `return n => { while (n--) ${step}; return end(currentTier()); }`,
    "an outer loop": step => `return n => { while (n--) { for (let i = 0; i < n % 7; ++i) state.sink = i; ${step}; } return end(currentTier()); }`,
    "recursion": step => `function run(n) { if (n > 1) return Math.min(run(n >> 1), run(n >> 1)); ${step}; return end(currentTier()); } return run`,
    "an inlined tail call": step => `"use strict"; function run(n) { ${step}; if (n) return run(n - 1); return 0; } return n => end(run(n) + currentTier()) | 0`,
};

const peak = new Float64Array(1);
function end(tier) {
    peak[0] = Math.max(peak[0], heapCapacity());
    return tier;
}
const [short, long] = [8, 16384].map(length => Array.from({ length }, (_, i) => i));

const failures = [];
for (const [what, step] of Object.entries(steps)) {
    for (const [where, repeat] of Object.entries(repeaters)) {
        const run = new Function(repeat(step))();
        noInline(run);
        fullGC();
        state.array = short;
        shouldReachTier(`${what} in ${where}`, () => run(8));
        state.array = long;
        const before = peak[0] = heapCapacity();
        // That is 64 MB or more.
        run(512);
        if (peak[0] - before > 40e6)
            failures.push(`${what} in ${where}`);
    }
}
shouldBe(failures.join(), "");
