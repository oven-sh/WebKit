//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useRegExpJIT=0")
load("./resources/harness.js", "caller relative");

// The marker does not wait for a RegExp that is being compiled, since the threads that allocate would wait with it.
// If it does, it counts the bytecode a second time, which is easier to tell than a pause.
const source = Array.from({ length: 2500 }, (_, i) => (i * 2654435761).toString(36) + "+").join("|");

// The list keeps the marker away from it until the compilation has begun.
const kept = { first: { } };
for (let i = 0; i < 30000; ++i)
    kept.first = { next: kept.first };
function keepAtEndOfList(pattern) {
    let last = kept.first;
    while (last.next)
        last = last.next;
    last[pattern.length] = new RegExp(pattern, "iu");
}

let timesCountedTwice = 0;
for (const pattern of [source, source + "|x", source + "|xx"]) {
    keepAtEndOfList(pattern);
    const before = fullGC();

    const state = { hasCollected: false };
    const collector = new Thread(() => {
        const size = fullGC();
        Atomics.store(state, "hasCollected", true);
        return size;
    });
    while (!$vm.isMarking() && !Atomics.load(state, "hasCollected"));
    new RegExp(pattern, "iu").test("a text");
    const counted = collector.join() - before;
    const size = fullGC() - before;
    assert(size > 100000, `the bytecode counts as ${size} bytes`);
    timesCountedTwice += counted > size * 1.5;
}

// The marker may lose its processor just in front of the lock.
assert(timesCountedTwice < 2, "the marker has waited");
