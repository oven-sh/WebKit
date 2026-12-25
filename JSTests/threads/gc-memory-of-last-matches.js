//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const subject = "ab".repeat(50000);
const numberOfThreads = 8;

// Each of the threads needs a VM of its own.
function runAtOnce(work) {
    const gate = { arrived: 0 };
    const threads = Array.from({ length: numberOfThreads }, () => new Thread(() => {
        Atomics.add(gate, "arrived", 1);
        while (Atomics.load(gate, "arrived") < numberOfThreads) { }
        work();
    }));
    for (const thread of threads)
        thread.join();
}

function size() {
    gc();
    return gcHeapSize();
}

function checkThatNothingIsKept(match) {
    runAtOnce(() => { });
    const before = size();
    runAtOnce(match);
    // These get the VMs of the threads that have ended.
    runAtOnce(() => { });
    assert(size() < before + 400000, match + " keeps memory after its thread has ended");
}

checkThatNothingIsKept(() => assert(subject.substring(0, 99998).match(/a/g).length === 49999));
checkThatNothingIsKept(() => {
    const own = "ab".repeat(500000);
    own.charCodeAt(0);
    assert(own.substring(0, 1000).match(/c/g) === null);
});
