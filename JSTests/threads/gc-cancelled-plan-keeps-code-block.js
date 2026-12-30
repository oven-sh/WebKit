//@ skip unless $jitTests and $isWasmPlatform and supportsJSThreads?
//@ slow!
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--fireNoThreadsWatchpointAtStart=1", "--useFTLJIT=0", "--validateDoesGC=0", "--scribbleFreeCells=1", "--sweepSynchronously=1", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForOptimizeSoon=100")
load("./resources/words-on-stack.js", "caller relative");

// A finished compilation whose references have not been marked yet may still be needed: they can be marked, and the code installed, later in the same
// collection. Its CodeBlock has to be visited in any case, even if something else has marked it, such as a word on the stack.

// Marking goes on for some time after each round of the constraints.
const map = new WeakMap, firstKey = { };
for (let key = firstKey, i = 0; i < 6; i++) {
    let list = { };
    const next = list;
    for (let j = 0; j < 1.5e5; j++)
        list = { list };
    map.set(key, list);
    key = next;
}

const over = new Int32Array(new SharedArrayBuffer(4));
const spinner = new Thread(() => { while (!Atomics.load(over, 0)); });
function prepare(round)
{
    const all = [];
    for (let i = 0; i < 100; i++) {
        const box = [new Function("x", `return () => x + ${round * 1000 + i};`)];
        const func = new Function("box", "x", `${"box[0](x);".repeat(8)} return box[0](${round * 1000 + i});`);
        noInline(func);
        noFTL(func);
        for (let j = 0; j < 4; j++)
            func(box, j);
        noDFG(func.neighbour = new Function(`// ${round * 1000 + i}`));
        all.push({ func, box });
    }
    sleepSeconds(0.2);
    for (const { func, box } of all) {
        for (let j = 0; j < 4; j++)
            func(box, j);
    }
    for (const { func, box } of all) {
        for (let j = 0; j < 60; j++)
            func(box, j);
        box[0] = null;
        func.neighbour();
    }
    return all;
}
noDFG(prepare);
for (let round = 0; round < 5; round++) {
    globalThis.all = prepare(round);
    fullGC();
    collectWithWordsFor(all.map(({ func }) => regionOfCode(func.neighbour)));
}
Atomics.store(over, 0, 1);
spinner.join();
