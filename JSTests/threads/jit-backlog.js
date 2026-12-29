//@ slow!
//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadTimeSlice=4000")
//@ run("kept-apart", "--jsThreadsKeptApart=512")
//@ run("sharing", "--jsThreadsKeptApart=0", "-e", "hasTwoCarriersAtMost = true")
load("./resources/harness.js", "caller relative");

const functions = Array.from({ length: 200 }, (_, i) => new Function(`return ${i}`));
const run = func => new Thread(() => (functions.forEach(other => other()), func())).asyncJoin();
const runAll = (count, func) => Promise.all(Array.from({ length: count }, (_, index) => run(() => func(index))));

function work(seconds)
{
    for (const end = preciseTime() + seconds; preciseTime() < end;) { }
}

// Each runs for long enough that the next is overdue.
async function fewRunAtOnce()
{
    const state = { running: 0 };
    const counts = await runAll(40, () => {
        const count = Atomics.add(state, "running", 1) + 1;
        work(0.15);
        Atomics.sub(state, "running", 1);
        return count;
    });
    assert(counts.sort((a, b) => a - b)[counts.length / 2] <= 3, `at once: ${counts}`);
}

async function strangerDoesNotWait()
{
    if (globalThis.hasTwoCarriersAtMost)
        return;
    const state = { started: 0, isCancelled: 0 };
    const backlog = runAll(400, () => {
        Atomics.add(state, "started", 1);
        if (!Atomics.load(state, "isCancelled"))
            work(0.01);
    });
    const started = await new Thread(() => Atomics.load(state, "started")).asyncJoin();
    Atomics.store(state, "isCancelled", 1);
    await backlog;
    assert(started < 200, `it came after ${started}`);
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
    for (const test of [stolenAreNotLeftBehind, fewRunAtOnce, strangerDoesNotWait, spinnersAllStart, forkersAllStart, joinersAllStart])
        await test();
});
