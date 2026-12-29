//@ slow!
//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--jsThreadCarriers=2", "--jsThreadsKeptApart=512")
//@ run("default")
//@ run("starvation", "-e", "testsStarvation = true")
load("./resources/harness.js", "caller relative");

// So many that a VM counts as taking 100 ms to warm up.
const functions = Array.from({ length: 2000 }, (_, i) => new Function(`return ${i}`));
const callAll = () => functions.forEach(func => func());
const runThreads = (count, func) => Promise.all(Array.from({ length: count }, () => new Thread(func).asyncJoin()));

function work(seconds)
{
    for (const end = preciseTime() + seconds; preciseTime() < end;) { }
}

async function becomeLarge()
{
    callAll();
    await runThreads(1, callAll);
}

// Threads keep ending, but no VM becomes free.
async function secondsToStartForkers()
{
    const state = { missing: $vm.numberOfThreadVMs() + 16 }, start = preciseTime();
    await runThreads(state.missing, () => {
        Atomics.sub(state, "missing", 1);
        while (Atomics.load(state, "missing"))
            new Thread(work, 0.001).join();
    });
    return preciseTime() - start;
}

async function testStarvation()
{
    const small = await secondsToStartForkers();
    await becomeLarge();
    const large = await secondsToStartForkers();
    assert(large < 3 * small + 4, `${large} s, and ${small} s in a small program`);
}

async function testGrowth()
{
    await becomeLarge();

    // Each runs for long enough that the next is overdue.
    const start = preciseTime();
    await runThreads(40, () => work(0.06));
    const count = $vm.numberOfThreadVMs(), seconds = preciseTime() - start;
    assert(count <= 4 + seconds * 10, `${count} VMs after ${seconds} s`);

    // Threads that wait for each other without blocking still all start.
    const state = { missing: count + 4 };
    await runThreads(state.missing, () => {
        Atomics.sub(state, "missing", 1);
        while (Atomics.load(state, "missing")) { }
    });
}

asyncTest(globalThis.testsStarvation ? testStarvation : testGrowth);
