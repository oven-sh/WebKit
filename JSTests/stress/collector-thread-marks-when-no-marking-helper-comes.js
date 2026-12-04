//@ runDefault("--useDollarVM=1", "--numberOfGCMarkers=2", "--useStochasticMutatorScheduler=1", "--gcIncrementScale=0")

// A collector thread that has the conn in the concurrent phase, beside a thread that runs with heap access, leaves the
// marking to the helpers and waits for them (SlotVisitor::drainInParallelPassively). The helpers are tasks of the pool of
// helper threads that every heap of the process shares, and the pool promises no collector a thread. Where no helper is in
// its collection, the collector thread marks (Collector::runConcurrentPhase). Upstream waits for a helper there: nothing
// marks until one comes.
//
// Here the pool has one thread for the helpers of all heaps. An agent asks for a collection and sleeps in Atomics.wait(),
// which keeps its heap access: only the agent can end that collection, and the collection keeps the thread. The main thread
// asks for a collection, gives the conn to its collector thread and goes on. A cell that was not marked gets marked while
// the main thread keeps its heap access and does not look at the collection, the collection ends, and no task of the pool
// ran for it.
//
// The last two options are the defaults of a machine with four processors or more. With the stochastic scheduler the
// collector thread marks, or waits, until nothing is left to mark: with fewer processors it stops after 2 ms at most and
// gives the conn to the thread that runs. With no increment scale, a thread that allocates does not mark: with one
// processor it does.

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(what + ": " + actual + ", expected " + expected);
}

function waitUntil(isTrue, what) {
    for (let turns = 0; !isTrue(); turns++) {
        if (turns > 10000)
            throw new Error("never: " + what + ". The pool: " + JSON.stringify($vm.helperThreadPoolStatistics()));
        $.agent.sleep(1);
    }
}

const pool = () => $vm.helperThreadPoolStatistics();
const sleeps = 0;
const wakes = 1;
const state = new Int32Array(new SharedArrayBuffer(8));
$.agent.start(`
    $.agent.receiveBroadcast(buffer => {
        const state = new Int32Array(buffer);
        const keep = [];
        const grow = () => {
            for (let n = 0; n < 4; n++)
                keep.push(new Map(Array.from({ length: 20000 }, (_, i) => [i, { k: "v" + i + n, a: [i] }])));
        };
        grow();
        // A full collection that is asked for here comes back under way where marking takes longer than the
        // collector's first turn. The time of all collections grows when one ends: a collection that ends before
        // this thread sleeps is tried again with more to mark.
        let time;
        for (;;) {
            time = $vm.totalGCTime();
            $vm.gcSweepAsynchronously();
            if ($vm.totalGCTime() === time)
                break;
            grow();
        }
        // Nothing is allocated from here to the sleep, so this thread does not look at its collection again before it.
        Atomics.store(state, ${sleeps}, 1);
        Atomics.wait(state, ${wakes}, 0);
        const wasUnderWay = $vm.totalGCTime() === time;
        $.agent.report(String(wasUnderWay));
        $.agent.leaving();
    });
`);
$.agent.broadcast(state.buffer);

globalThis.live = [];
const grow = () => {
    for (let n = 0; n < 4; n++)
        live.push(new Map(Array.from({ length: 20000 }, (_, i) => [i, { k: "v" + i + n, a: [i] }])));
};
grow();
waitUntil(() => Atomics.load(state, sleeps) === 1, "the agent asks for a collection and sleeps");
// No collection of the main heap is under way behind fullGC(), so the helper that the pool runs is the agent's.
fullGC();
waitUntil(() => pool().GC.running === 1, "the helper of the agent's collection has the one thread of the pool");

// A cell that the collection under way has not marked, or undefined. This allocates nothing.
const places = [19999, 17000, 13000, 9000, 5000, 1000];
function cellNotMarked() {
    for (let map = live.length; map--;) {
        for (let place = 0; place < places.length; place++) {
            const entry = live[map].get(places[place]);
            if (!$vm.isMarked(entry))
                return entry;
        }
    }
}

try {
    let time;
    let cell;
    for (;;) {
        time = $vm.totalGCTime();
        $vm.gcSweepAsynchronously();
        // This thread has begun the collection, or begins it where it next looks at it: a collector thread that has not
        // come to rest behind fullGC() takes the request, and gives it to the thread that it cannot stop. A request for
        // a collection is such a look, and it adds nothing while the one before it is not served. The pool is asked for
        // the helpers of a collection from its begin to its end.
        for (let turns = 0; pool().GC.demand !== 2 && $vm.totalGCTime() === time; turns++) {
            if (turns > 10000)
                throw new Error("never: the collection of the main heap begins. The pool: " + JSON.stringify(pool().GC));
            $.agent.sleep(1);
            $vm.gcSweepAsynchronously();
        }
        cell = cellNotMarked();
        // A thread that gives its heap access away gives the conn to its collector thread.
        if (cell && $vm.totalGCTime() === time) {
            flashHeapAccess();
            if ($vm.totalGCTime() === time)
                break;
        }
        // The collection ended, or its first turn marked every cell that this test looks at: again, with more to mark.
        fullGC();
        grow();
    }
    const tasks = pool().GC.tasks;
    // This thread has its heap access and does not look at the collection: nothing is allocated here. So the collector
    // thread cannot stop it, it does not mark, and no helper is there. The collector thread marks.
    for (let turns = 0; !$vm.isMarked(cell); turns++) {
        if (turns > 10000)
            throw new Error("the collector thread did not mark. The pool: " + JSON.stringify(pool().GC));
        $.agent.sleep(1);
    }
    // When the collector thread has nothing left to mark, it gives the conn to this thread, and this one gives it back
    // where it gives its heap access away, as a thread does that waits for input. The collector thread then ends the
    // collection.
    for (let turns = 0; $vm.totalGCTime() === time; turns++) {
        if (turns > 10000)
            throw new Error("the collection of the main heap did not end. The pool: " + JSON.stringify(pool().GC));
        $.agent.sleep(1);
        flashHeapAccess();
    }
    shouldBe(pool().GC.tasks, tasks, "tasks of the pool for helpers, with its one thread in the agent's collection");
} finally {
    Atomics.store(state, wakes, 1);
    Atomics.notify(state, wakes);
}

let report;
while (!(report = $.agent.getReport()))
    $.agent.sleep(1);
shouldBe(report, "true", "the collection of the agent was under way through its sleep");
