//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--forceRAMSize=8589934592", "--smallHeapGrowthFactor=3", "--largeHeapGrowthFactor=3", "--maxEdenSizePerJSThread=1048576")
load("./resources/harness.js", "caller relative");

// Buffers count towards the size of the heap, and nothing touches their pages.
const MB = 1024 * 1024;
const numberOfBuffers = 100;
const kept = Array.from({ length: numberOfBuffers }, () => new ArrayBuffer(2 * MB));
let next = 0;

function replace(megabytes)
{
    for (let i = 0; i < megabytes; i += 2)
        kept[next++ % numberOfBuffers] = new ArrayBuffer(2 * MB);
}

// Pauses that interrupt no allocation cost nothing, which takes the speed of the machine out of the size of eden.
function forgetCostOfPauses()
{
    for (let i = 0; i < 20; ++i)
        edenGC();
}

function test()
{
    new Thread(() => { }).join();
    fullGC();
    // This tells that old cells die.
    for (let i = 0; i < 10; ++i) {
        replace(20);
        edenGC();
    }
    fullGC();
    // One that frees nothing, or eden gets as large as that.
    fullGC();

    const alive = $vm.heapExtraMemorySize();
    let largest = alive;
    for (let isFull = false; !isFull;) {
        forgetCostOfPauses();
        largest = $vm.heapExtraMemorySize();
        assert(largest < 2.5 * alive, "no full collection came");
        // This asks for a collection, as edenGC() is never a full one.
        const before = $vm.totalGCTime();
        replace(60);
        for (const deadline = preciseTime() + 30; $vm.totalGCTime() === before; sleepSeconds(0.001))
            assert(preciseTime() < deadline, "no collection came");
        isFull = $vm.heapExtraMemorySize() < largest;
    }
    assert(largest > 1.5 * alive, "a full collection came early");
}

const options = jscOptions();
if (options.useGenerationalGC && !options.forceMiniVMMode && !options.collectContinuously && !options.slowPathAllocsBetweenGCs && !options.gcMaxHeapSize)
    test();
