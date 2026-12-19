//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const MB = 1024 * 1024;

function fill(holder) {
    for (let i = 0; i < holder.length; ++i)
        holder[i] = new Array(500).fill(i);
}

function checkThatMemoryIsFreed(fillOnThread) {
    gc();
    const capacityBefore = heapCapacity();
    const sizeBefore = gcHeapSize();
    const holder = new Array(6000).fill(null);
    fillOnThread(holder);
    gc();
    assert(gcHeapSize() > sizeBefore + 20 * MB, "the size counts every thread's cells");
    assert(heapCapacity() > capacityBefore + 16 * MB, "the capacity counts every thread's blocks");

    holder.fill(null);
    gc();
    assert(gcHeapSize() < sizeBefore + MB);
    for (const deadline = preciseTime() + 60; heapCapacity() > capacityBefore + 4 * MB; sleepSeconds(0.01))
        assert(preciseTime() < deadline, "the blocks were not freed");
}

checkThatMemoryIsFreed(holder => new Thread(fill, holder).join());

const finish = new Latch;
let sleeper;
checkThatMemoryIsFreed(holder => {
    const filled = new Latch;
    sleeper = new Thread(() => {
        fill(holder);
        filled.open();
        finish.wait();
    });
    filled.wait();
});
finish.open();
sleeper.join();
