//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Code that was compiled for a thread, but that it has not installed before it went to sleep, keeps nothing alive.
const rounds = 12;
const lists = Array(rounds).fill(null);
const sleep = { over: 0, asleep: 0 };
const threads = [];
for (let round = 0; round < rounds; round++) {
    // The code refers to the array.
    const work = loadString(`(function () {
            let list = Array.from({ length: 2000 + ${round} * 700 }, () => ({ n: 0 }));
            const add = () => { for (let i = 0; i < list.length; i++) list[i].n++; };
            for (let i = 0; i < 3; i++)
                add();
            return list;
        })`);
    threads.push(new Thread(() => {
        // A WeakRef that is made here would keep it alive until this job ends.
        lists[round] = work();
        Atomics.add(sleep, "asleep", 1);
        while (!Atomics.load(sleep, "over"))
            Atomics.wait(sleep, "over", 0);
    }));
}
while (Atomics.load(sleep, "asleep") < rounds)
    Atomics.wait(sleep, "asleep", 0, 1);
const references = lists.map(list => new WeakRef(list));
lists.fill(null);
releaseWeakRefs();
// A compiler may still be at work.
const deadline = preciseTime() + 20;
let kept;
do {
    sleepSeconds(0.01);
    fullGC();
    releaseWeakRefs();
    kept = references.filter(reference => reference.deref()).length;
    releaseWeakRefs();
} while (kept > rounds / 4 && preciseTime() < deadline);
Atomics.store(sleep, "over", 1);
Atomics.notify(sleep, "over");
for (const thread of threads)
    thread.join();
// A stale word of a stack can keep some.
assert(kept <= rounds / 4, `${kept} of ${rounds} arrays were kept`);
