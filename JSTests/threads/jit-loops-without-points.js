//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/meetings.js", "caller relative");

// A loop with no shared access tests its folds once. Each of these reads a flag in some way, behind which the fold has to be new.
const test = (name, body, change) => atEachNode(name, {
    make: () => [{ view: null, shared: new Int32Array(2), buffer: new ArrayBuffer(8) }, 3],
    use: `use(o, n) { let isStale = 0, up = 0; ${body} return isStale; }`,
    change,
    check: isStale => isStale === 0,
});
// The branch keeps the order, and the fold comes first so that the flag is from the turn before.
const loop = (read, more = "") => `for (let i = 0; i < n; i = i + 1 & 7) { isStale |= up & folded === "old"; ${more} if (${read} + i & 1) up = ~i & 1; else up = i & 1; }`;

const raiseShared = o => { o.shared[0] = 1; };
test("a flag in front of the loop", `const first = o.shared[0]; ${loop("first")}`, raiseShared);
test("a flag in each turn", `const view = o.shared; ${loop("view[0]")}`, raiseShared);
test("a flag in one branch", `const view = o.shared; ${loop("(i === 1 ? view[0] : 0)")}`, raiseShared);
test("a flag beside a private view", `const view = new Int32Array(n), shared = o.shared; ${loop("view[0]", "view[0] = shared[0];")}`, raiseShared);
test("a view that is new or not", `const view = (globalThis.takesNew = !globalThis.takesNew) ? new Int32Array(n) : o.shared; ${loop("view[0]")}`, raiseShared);
test("a new view of a buffer", `const view = new Int32Array(o.buffer); ${loop("view[0]")}`, o => { new Int32Array(o.buffer)[0] = 1; });

const show = (o, view) => { o.view = view; };
noInline(show);
for (const [inFront, inLoop, find = view => view] of [
    ["o.view = view;"],
    ["show(o, view);"],
    ["o.view = view.subarray(0);"],
    ["o.view = view.buffer;", "", buffer => new Int32Array(buffer)],
    ["o.view = [view];", "", list => list[0]],
    ["o.view = { view };", "", holder => holder.view],
    ["", "if (!i) o.view = view;"],
])
    test(inFront || inLoop, `const view = new Int32Array(n); ${inFront} ${loop("view[0]", inLoop)}`, o => { if (o.view) find(o.view)[0] = 1; });

// A fold that ends such a loop is seen at the end of a strip.
for (const [id, work] of ["", "view[i & 1] = i;"].entries()) {
    const [spin, stop] = new Function(`let stops = false; // ${id}
        return [(limit, started) => { const tier = currentTier(), view = new Int32Array(2); started[0] = 1; for (let i = 0; i !== limit && !stops; i = i + 1 & 255) { ${work} } return tier; }, () => { stops = true; }];`)();
    noInline(spin);
    const started = new Int32Array(1), unused = new Int32Array(1);
    shouldReachTier("spin", () => spin(5, unused));
    const stopper = new Thread(() => { while (!Atomics.load(started, 0)) { } stop(); });
    spin(-1, started);
    stopper.join();
}
