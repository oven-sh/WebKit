//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Code that was compiled for a thread, but that it has not installed before it went to sleep, does not keep alive what it refers to weakly.
// A thread that native code has blocked does nothing at all meanwhile.
const rounds = 12;
// A native function leaves parts of its frame as they were, and a collection scans those. So what has used the list lies far below such a frame.
const callFarBelow = (frames, func) => { frames ? callFarBelow(frames - 1, func) : func(); };
function countKept(secondsInNativeCode)
{
    // A collection cancels the compilation of a function only once in each VM. Then only an installation helps, so without one nothing is shared.
    const makeList = secondsInNativeCode ? "(({ length }, make) => { const array = []; while (length--) array.push(make()); return array; })" : "Array.from";
    const lists = Array(rounds).fill(null);
    const sleep = { over: 0, asleep: 0 };
    const threads = [], start = preciseTime();
    for (let round = 0; round < rounds; round++) {
        // The code refers to the array, or to the structures of objects that have it as their prototype, before and after they get a property.
        const work = loadString(`(function () {
                let list = ${makeList}({ length: 2000 + ${round} * 700 }, () => ({ n: 0 }));
                const add = ${round & 1} ? (prototype => () => { for (let i = 0; i < 5000; i++) { const object = Object.create(prototype); object.added = i; } })(list) : () => { for (let i = 0; i < list.length; i++) list[i].n++; };
                for (let i = 0; i < 3; i++)
                    add();
                return list;
            })`);
        threads.push(new Thread(() => {
            // A WeakRef that is made here would keep it alive until this job ends.
            callFarBelow(100, () => { lists[round] = work(); });
            Atomics.add(sleep, "asleep", 1);
            if (secondsInNativeCode)
                return sleepSeconds(secondsInNativeCode);
            while (!Atomics.load(sleep, "over"))
                Atomics.wait(sleep, "over", 0);
        }));
    }
    while (Atomics.load(sleep, "asleep") < rounds)
        Atomics.wait(sleep, "asleep", 0, 1);
    let references;
    callFarBelow(100, () => { references = lists.map(list => new WeakRef(list)); });
    lists.fill(null);
    releaseWeakRefs();
    // A compiler keeps alive what its code will refer to.
    const isCompiling = () => { const { JIT } = $vm.helperThreadPoolStatistics(); return JIT.running || JIT.demand; };
    for (let looks = 0; looks < 5; looks = isCompiling() ? 0 : looks + 1)
        sleepSeconds(0.01);
    fullGC();
    releaseWeakRefs();
    fullGC();
    const kept = references.filter(reference => reference.deref()).length;
    releaseWeakRefs();
    const areAsleep = !secondsInNativeCode || preciseTime() < start + secondsInNativeCode;
    Atomics.store(sleep, "over", 1);
    Atomics.notify(sleep, "over");
    for (const thread of threads)
        thread.join();
    return areAsleep ? kept : "too late";
}
shouldBe(countKept(0), 0);
// On a slow machine the compilers may need longer than the threads are blocked.
let kept = "too late";
for (let seconds = 1; kept === "too late"; seconds *= 4)
    kept = countKept(seconds);
shouldBe(kept, 0);
