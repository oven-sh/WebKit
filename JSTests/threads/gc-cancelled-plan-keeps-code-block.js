//@ skip unless $jitTests and supportsJSThreads?
//@ slow!
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--fireNoThreadsWatchpointAtStart=1", "--useFTLJIT=0", "--validateDoesGC=0", "--scribbleFreeCells=1", "--sweepSynchronously=1", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForOptimizeSoon=100", "--maxPerThreadStackUsage=4194304")
load("./resources/harness.js", "caller relative");

// A finished compilation whose references have not been marked yet may still be needed: they can be marked, and the code installed, later in the same
// collection. Its CodeBlock has to be visited in any case, even if something else has marked it, such as a word on the stack.

// Calls itself with words that point at the given blocks on the stack, and then the import.
const body = [0, 0x20, 1, 4, 0x40, 0x20, 0, 0x42, 16, 0x7c, 0x20, 1, 0x41, 1, 0x6b, 0x10, 1, 0x1a, 5, 0x10, 0, 0x0b, 0x20, 0, 0x0b];
const bytes = new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 1, 10, 2, 0x60, 0, 0, 0x60, 2, 0x7e, 0x7f, 1, 0x7e, 2, 7, 1, 1, 0x65, 1, 0x74, 0, 0, 3, 2, 1, 1, 7, 5, 1, 1, 0x66, 0, 1, 10, body.length + 2, 1, body.length, ...body]);
let then;
const keepWords = new WebAssembly.Instance(new WebAssembly.Module(bytes), { e: { t() { then(); } } }).exports.f;
function collectWithWords(blocks)
{
    then = () => blocks.length ? keepWords(blocks.pop() << 14n, 1023) : fullGC();
    then();
}
const blockOf = func => BigInt(/\[(0x[0-9a-f]+)/.exec($vm.codeBlockFor(func))[1]) >> 14n;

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
    collectWithWords([...new Set(all.map(({ func }) => blockOf(func.neighbour)))].slice(-14));
}
Atomics.store(over, 0, 1);
spinner.join();
