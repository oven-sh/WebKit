//@ slow!
//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadTimeSlice=10000", "--jsThreadsAnswerRequests=0")
//@ run("kept-apart", "--jsThreadsKeptApart=512")
//@ run("sharing", "--jsThreadsKeptApart=0")
load("./resources/harness.js", "caller relative");

const functions = Array.from({ length: 200 }, (_, i) => new Function(`return ${i}`));
const run = func => new Thread(() => (functions.forEach(other => other()), func())).asyncJoin();
const runAll = (count, func) => Promise.all(Array.from({ length: count }, (_, index) => run(() => func(index))));

function work(seconds)
{
    for (const end = preciseTime() + seconds; preciseTime() < end;) { }
}

// The first keeps calling functions that are new to its VM, for much longer than it takes the others to be overdue.
async function fewStartDuringWarmUpUnlessForRequests()
{
    const cold = Array.from({ length: globalThis.answersRequests ? 3000 : 500 }, (_, i) => new Function(`return ${i} // cold`));
    cold.forEach(func => func());
    const state = { started: 0, result: 0 };
    await runAll(8, () => {
        Atomics.add(state, "started", 1);
        for (let i = 0; i < cold.length && !state.result && state.started <= 3; ++i) {
            cold[i]();
            work(0.001);
        }
        Atomics.compareExchange(state, "result", 0, state.started);
    });
    assert(state.result <= 3 === !globalThis.answersRequests, `${state.result} have started`);
}

// The first takes a quarter of the queue with it, and needs the second. The rest is refilled as it ends.
async function stolenAreNotLeftBehind()
{
    const state = { hasSecondRun: 0 }, deadline = preciseTime() + 30;
    const isWaiting = () => !Atomics.load(state, "hasSecondRun") && preciseTime() < deadline;
    await Promise.all([
        run(() => work(0.1)),
        run(() => { while (isWaiting()) { } }),
        run(() => Atomics.store(state, "hasSecondRun", 1)),
        ...Array.from({ length: 200 }, async () => {
            while (isWaiting())
                await run(() => work(0.002));
        }),
    ]);
    assert(preciseTime() < deadline);
}

async function spinnersAllStart()
{
    const state = { missing: 4 };
    await runAll(8, index => {
        if (index % 2)
            return;
        Atomics.sub(state, "missing", 1);
        while (Atomics.load(state, "missing")) { }
    });
}

// Threads keep ending, but no VM becomes free.
async function forkersAllStart()
{
    const state = { missing: 8 };
    await runAll(8, () => {
        Atomics.sub(state, "missing", 1);
        while (Atomics.load(state, "missing"))
            new Thread(work, 0.001).join();
    });
}

// The same with Threads that the root has started.
async function joinersAllStart()
{
    const state = { missing: 4, next: 0 }, tasks = [];
    const joiners = runAll(4, () => {
        Atomics.sub(state, "missing", 1);
        while (Atomics.load(state, "missing")) {
            if (Atomics.load(state, "next") < tasks.length)
                tasks[Atomics.add(state, "next", 1)]?.join();
        }
    });
    while (Atomics.load(state, "missing")) {
        if (tasks.length < Atomics.load(state, "next") + 50)
            tasks.push(new Thread(work, 0.001));
    }
    await joiners;
}

asyncTest(async () => {
    functions.forEach(func => func());
    await run(() => { });
    for (const test of [fewStartDuringWarmUpUnlessForRequests, stolenAreNotLeftBehind, spinnersAllStart, forkersAllStart, joinersAllStart])
        await test();
});
