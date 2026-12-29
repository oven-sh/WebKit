//@ slow!
//@ skip unless $jitTests and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--jsThreadCarriers=2", "--jsThreadsKeptApart=512")
load("./resources/harness.js", "caller relative");

// So many that a VM counts as taking 100 ms to warm up.
const functions = Array.from({ length: 2000 }, (_, i) => new Function(`return ${i}`));
const callAll = () => functions.forEach(func => func());
const runThreads = (count, func) => Promise.all(Array.from({ length: count }, () => new Thread(func).asyncJoin()));

asyncTest(async () => {
    callAll();
    await runThreads(1, callAll);

    // Each runs for long enough that the next is overdue.
    const start = preciseTime();
    await runThreads(40, () => {
        for (const end = preciseTime() + 0.06; preciseTime() < end;) { }
    });
    const count = $vm.numberOfThreadVMs(), seconds = preciseTime() - start;
    assert(count <= 4 + seconds * 10, `${count} VMs after ${seconds} s`);

    // Threads that wait for each other without blocking still all start.
    const state = { missing: count + 4 };
    await runThreads(state.missing, () => {
        Atomics.sub(state, "missing", 1);
        while (Atomics.load(state, "missing")) { }
    });
});
