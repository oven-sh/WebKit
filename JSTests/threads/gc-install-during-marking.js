//@ skip unless $jitTests and supportsJSThreads?
//@ slow!
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--validateDoesGC=0", "--scribbleFreeCells=1", "--sweepSynchronously=1", "--verifyGC=1", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForOptimizeSoon=100", "--useFTLJIT=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")
load("./resources/harness.js", "caller relative");

// Threads install code while a collection marks, and its CodeBlock has been visited already. The install has to have it visited again.
const seconds = 4;
// Marking goes on for some time after each round of the constraints.
const map = new WeakMap, firstKey = { };
for (let key = firstKey, i = 0; i < 4; i++) {
    let list = { };
    const next = list;
    for (let j = 0; j < 3e4; j++)
        list = { list };
    map.set(key, list);
    key = next;
}

const over = new Int32Array(new SharedArrayBuffer(4));
function work(index)
{
    let random = index + 1;
    const below = limit => (random = (Math.imul(random, 1103515245) + 12345) >>> 0, (random >>> 8) % limit);
    const fresh = [
        id => [new Function("x", `return x + ${id};`)],
        id => [Object.assign(Object.create({ inherited: id }), { [`a${id}`]: id, a: id })],
    ];
    const bodies = [id => `for (let i = 0; i < 200; i++) sum += b[0](i);`, id => `for (let i = 0; i < 200; i++) sum += b[0].a + b[0].inherited;`];
    let live = [];
    while (!Atomics.load(over, 0)) {
        const batch = Array.from({ length: 12 }, () => {
            const id = Atomics.add(counter, 0, 1), kind = below(2);
            const func = new Function("b", `let sum = ${id}; ${bodies[kind](id)} return sum;`);
            noInline(func);
            return { id, kind, func, box: fresh[kind](id) };
        });
        for (const { func, box } of batch) {
            for (let calls = 5 + below(30); calls--;)
                func(box);
        }
        for (const entry of batch) {
            if (!below(3))
                entry.box[0] = fresh[entry.kind](entry.id)[0];
        }
        sleepSeconds(below(30) / 1000);
        live = live.slice(-24).concat(batch);
        for (const { func, box } of live)
            func(box);
    }
    return true;
}
const counter = new Int32Array(new SharedArrayBuffer(4));
noDFG(work);
const spinner = new Thread(() => { while (!Atomics.load(over, 0)); });
const threads = Array.from({ length: 4 }, (_, index) => new Thread(work, index));
for (const deadline = preciseTime() + seconds; preciseTime() < deadline;) {
    if (Math.random() < 0.5)
        edenGC();
    else
        fullGC();
    sleepSeconds(Math.random() * 0.12);
}
Atomics.store(over, 0, 1);
for (const thread of [spinner, ...threads])
    thread.join();
