//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--forceRAMSize=8589934592", "--largeHeapSize=33554432")
load("./resources/harness.js", "caller relative");

// Buffers count towards the size of the heap, and nothing touches their pages.
const MB = 1024 * 1024;
const allocate = megabytes => Array.from({ length: megabytes * 4 }, () => new ArrayBuffer(MB / 4));
const heapSize = () => $vm.heapExtraMemorySize() / MB;

function makeGarbage(megabytes, prepare)
{
    // Pauses that interrupt no allocation cost nothing, which takes the speed of the machine out of the size of eden.
    for (let i = 0; i < 20; ++i)
        edenGC();
    prepare?.();
    const before = $vm.totalGCTime();
    for (let i = 0; i < megabytes; ++i)
        allocate(1);
    return () => $vm.totalGCTime() !== before;
}

function shouldCollectWithin(megabytes)
{
    const hasCollected = makeGarbage(megabytes);
    for (const deadline = preciseTime() + 30; !hasCollected(); sleepSeconds(0.001))
        assert(preciseTime() < deadline, `no collection within ${megabytes} MB`);
}

function shouldNotCollectWithin(megabytes, prepare)
{
    const hasCollected = makeGarbage(megabytes, prepare);
    assert(!$vm.isMarking() && !hasCollected(), `a collection within ${megabytes} MB`);
}

function testSizes()
{
    fullGC();
    shouldNotCollectWithin(8);

    new Thread(() => { }).join();
    shouldCollectWithin(4);
    new Thread(shouldCollectWithin, 4).join();

    // Eden grows with the heap.
    const kept = allocate(40);
    fullGC();
    shouldNotCollectWithin(6);
    shouldCollectWithin(16);
    kept.fill(null);
    fullGC();

    // Old garbage goes long before it is as much as the smallest heap without threads.
    const diesOld = allocate(12);
    edenGC();
    diesOld.fill(null);
    for (const deadline = preciseTime() + 30; heapSize() > 6; sleepSeconds(0.01)) {
        assert(preciseTime() < deadline, "no full collection came");
        allocate(1);
    }

    // Eden is not kept small while most of it survives.
    fullGC();
    shouldNotCollectWithin(16, () => {
        globalThis.survivor = new Array(80000).fill(0);
        edenGC();
    });
    shouldCollectWithin(4);

    // Nor for five seconds after the heap has been large.
    const large = allocate(80);
    const start = preciseTime();
    edenGC();
    large.fill(null);
    fullGC();
    const hasCollected = makeGarbage(16);
    assert(!hasCollected() || preciseTime() - start > 5, "eden became small at once");
}

// Each thread in turn is far ahead of its share and gives blocks back, between which its survivors lie.
function testTakingTurns()
{
    const lock = new Lock;
    const changed = new Condition;
    const kept = [];
    let turn = 0;
    inParallel(4, index => {
        for (let round = 0; round < 3; ++round) {
            lock.hold(() => {
                while (turn % 4 !== index)
                    changed.wait(lock);
                for (let i = 0; i < 20000; ++i) {
                    const item = { text: `item ${kept.length}`.toUpperCase(), numbers: [kept.length, i] };
                    if (!(i % 1000))
                        kept.push(item);
                }
                ++turn;
                changed.notifyAll();
            });
        }
    });
    shouldBe(kept.length, 240);
    kept.forEach(({ text, numbers }, i) => shouldBe(`${text} ${numbers}`, `ITEM ${i} ${i},${i % 20 * 1000}`));
}

const options = jscOptions();
if (options.useGenerationalGC && !options.forceMiniVMMode && !options.collectContinuously && !options.slowPathAllocsBetweenGCs && !options.gcMaxHeapSize)
    testSizes();
testTakingTurns();
