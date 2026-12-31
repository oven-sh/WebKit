//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--forceRAMSize=8589934592", "--smallHeapGrowthFactor=1.5", "--largeHeapGrowthFactor=1.5", "--maxEdenSizePerJSThread=1048576")
load("./resources/harness.js", "caller relative");

// Buffers count towards the size of the heap, and nothing touches their pages.
const MB = 1024 * 1024;
const allocate = megabytes => Array.from({ length: megabytes / 2 }, () => new ArrayBuffer(2 * MB));
const heapSize = () => $vm.heapExtraMemorySize() / MB;

// Pauses that interrupt no allocation cost nothing, which takes the speed of the machine out of the limit.
function forgetCostOfPauses()
{
    for (let i = 0; i < 20; ++i)
        edenGC();
}

function makeGarbage(megabytes)
{
    forgetCostOfPauses();
    const before = $vm.totalGCTime();
    for (let i = 0; i < megabytes; i += 2)
        allocate(2);
    return () => $vm.totalGCTime() !== before;
}

function shouldCollectWithin(megabytes)
{
    const hasCollected = makeGarbage(megabytes);
    for (const deadline = preciseTime() + 30; !hasCollected(); sleepSeconds(0.001))
        assert(preciseTime() < deadline, `no collection within ${megabytes} MB`);
}

function shouldNotCollectWithin(megabytes)
{
    const hasCollected = makeGarbage(megabytes);
    assert(!$vm.isMarking() && !hasCollected(), `a collection within ${megabytes} MB`);
}

function test()
{
    // That makes eden 160 MB without the limit, and 40 MB with it.
    const kept = allocate(280);
    const diesOld = allocate(40);
    fullGC();
    fullGC();
    shouldNotCollectWithin(100);

    new Thread(() => { }).join();
    fullGC();
    shouldNotCollectWithin(24);
    shouldCollectWithin(60);
    new Thread(shouldCollectWithin, 60).join();

    // Those are eden collections, until the old generation has used up its room.
    diesOld.fill(null);
    for (let i = 0; i < 3; ++i)
        shouldCollectWithin(60);
    edenGC();
    assert(heapSize() >= 320, "a full collection came early");
    const promoted = [];
    for (let i = 0; i < 7; ++i) {
        promoted.push(...allocate(20));
        forgetCostOfPauses();
    }
    shouldCollectWithin(80);
    edenGC();
    assert(heapSize() < 450, "no full collection came");

    // A small eden is of no use where cells die old.
    promoted.fill(null);
    fullGC();
    shouldNotCollectWithin(100);
    fullGC();
    shouldCollectWithin(60);
    shouldBe(kept.length, 140);
}

const options = jscOptions();
if (options.useGenerationalGC && !options.forceMiniVMMode && !options.collectContinuously && !options.slowPathAllocsBetweenGCs && !options.gcMaxHeapSize)
    test();
