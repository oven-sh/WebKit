//@ requireOptions("--useJSThreads=1", "--gcMaxHeapSize=33554432")
load("./resources/harness.js", "caller relative");

// No thread ever waits, so each frees its blocks while it allocates.
// It rightly keeps those for its part of eden, which is ten times what could be allocated during a pause: over 200 MB in
// optimized code. So gcMaxHeapSize holds eden at its minimum, in every tier and on every machine.
const MB = 1024 * 1024;
const numberOfThreads = 1;
const progress = { built: 0, isDone: false };
// This counts towards the size of the heap. In a small one, threads give back their blocks earlier.
const buffer = new ArrayBuffer(100 * MB);
const sizeOfBlocks = () => heapCapacity() - buffer.byteLength;

function build()
{
    const kept = [];
    for (let i = 0; i < 40000; ++i)
        kept.push(new Array(500).fill(i));
    // These have finalizers, but no destructors.
    for (let i = 0; i < 4000; ++i)
        kept.push(new Uint8Array(4096));
    // A compilation for entry at one of these loops holds the array until it is over.
    return kept.fill(null).length;
}

function makeGarbage()
{
    let sum = 0;
    for (let i = 0; i < 1000; ++i)
        sum += [i, i + 1].length + (i % 100 ? 0 : new Uint8Array(4096).length);
    return sum;
}

function test()
{
    const threads = Array.from({ length: numberOfThreads }, () => new Thread(() => {
        let sum = build();
        Atomics.add(progress, "built", 1);
        while (!Atomics.load(progress, "isDone"))
            sum += makeGarbage();
        return sum;
    }));
    let largest = 0;
    while (Atomics.load(progress, "built") < numberOfThreads) {
        makeGarbage();
        largest = Math.max(largest, sizeOfBlocks());
    }
    assert(largest > 100 * MB);
    // Some of it has been promoted. After a collection that frees much, eden gets as large as that, so the last one must not.
    gc();
    gc();
    let sum = 0;
    for (const deadline = preciseTime() + 30; sizeOfBlocks() > largest / 2; sum += makeGarbage())
        assert(preciseTime() < deadline, "the blocks were not freed");
    Atomics.store(progress, "isDone", true);
    for (const thread of threads)
        assert(thread.join() > 0);
}

// Otherwise every collection frees much.
if (jscOptions().useGenerationalGC)
    test();
