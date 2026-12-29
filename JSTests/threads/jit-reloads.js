//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
//@ requireOptions("--useReadsInFrontOfStrips=0") # These loops have no branch on their flag.
load("./resources/meetings.js", "caller relative");

// The FTL goes on with the value that it has loaded first, and compares each later load with that.
const viewOf = value => new Float64Array(4).fill(value);
var variable;
let lexical;

for (const [read, store] of [
    ["o.view", (o, view) => { o.view = view; }],
    ["o.rows[0]", (o, view) => { o.rows[0] = view; }],
    ["o.rows[0]", (o, view) => { o.rows = [view]; }],
    ["variable", (_, view) => { variable = view; }],
    ["lexical", (_, view) => { lexical = view; }],
]) {
    const turn = `{ const isUp = flag[0]; isStale |= isUp & ${read}[1] === 0.5; ++flag[1]; }`;
    for (const body of [turn + turn, `for (let i = 0; i < turns; ++i) ${turn}`]) {
        atEachNode(`${body} and ${store}`, {
            prepare() { },
            make: () => [{ view: viewOf(0.5), rows: [variable = lexical = viewOf(0.5)] }, new Int32Array(2), 2],
            use: `use(o, flag, turns) { let isStale = 0; ${body} return isStale; }`,
            change(o, flag) { store(o, viewOf(1.5)); flag[0] = 1; },
            check: (isStale, _, flag) => isStale === 0 && flag[1] === 2,
        });
    }
}

for (const angle of [1.5, -0.5, NaN, "1.5"]) {
    atEachNode(`an angle that becomes ${angle}`, {
        prepare() { },
        make: () => [{ angle: 0.5 }, new Int32Array(1), new Float64Array(4)],
        use(o, flag, out) { for (let i = 0; i < out.length; i += 2) { out[i] = flag[0]; out[i + 1] = Math.sin(o.angle); } },
        change(o, flag) { o.angle = angle; flag[0] = 1; },
        check: (result, o, flag, out) => !result && [0, 2].every(i => !out[i] || Object.is(out[i + 1], Math.sin(angle))),
    });
}
