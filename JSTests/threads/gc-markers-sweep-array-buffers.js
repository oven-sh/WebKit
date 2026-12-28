//@ requireOptions("--useJSThreads=1", "--parallelArrayBufferSweepThreshold=1")
load("./resources/harness.js", "caller relative");

// A buffer, its wrapper and its views can each be of another heap, and a marker frees it.
const threads = 4;
const count = 3000;
const rounds = 4;
const kept = [];
for (let round = 0; round < rounds; ++round) {
    // The first kind keeps its data in the collected heap.
    let arrays = inParallel(threads, () => Array.from({ length: count }, (_, i) => (i & 1 ? new Int32Array(4) : new Int32Array(new ArrayBuffer(16))).fill(i)));
    if (round & 1)
        edenGC();
    let buffers = inParallel(threads, thread => arrays[(thread + 1) % threads].map(array => array.buffer));
    kept.push(...inParallel(threads, thread => buffers[(thread + 1) % threads].map(buffer => new Int32Array(buffer, 4)).filter((_, i) => !(i % 7))));
    arrays = buffers = null;

    inParallel(threads, thread => {
        if (!thread)
            (round & 2 ? fullGC : edenGC)();
        for (let i = 0; i < count; ++i)
            new Int32Array(i & 1 ? 4 : new ArrayBuffer(16)).fill(-1).buffer;
    });
    for (const views of kept) {
        views.forEach((view, i) => {
            shouldBe(view[2], i * 7);
            shouldBe(new Int32Array(view.buffer)[0], i * 7);
        });
    }
}
