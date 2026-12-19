//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--scribbleFreeCells=1")
load("./resources/harness.js", "caller relative");

// Native code can wait while a MarkedArgumentBuffer in its frames is all that refers to some objects. More Threads than keep their stacks.
const state = { isDone: false };
const threads = Array.from({ length: 300 }, () => new Thread(() => {
    for (let round = 0; round < 4; ++round) {
        const objects = $vm.sleepWithArgumentBuffer(20, 100);
        shouldBe(objects.length, 100);
        objects.forEach((object, index) => shouldBe(object.index, index));
    }
}));
const collector = new Thread(() => {
    while (!Atomics.load(state, "isDone")) {
        edenGC();
        Array.from({ length: 10000 }, () => ({ index: -1 }));
        fullGC();
        Atomics.wait(state, "isDone", false, 1);
    }
});
threads.forEach(thread => thread.join());
Atomics.store(state, "isDone", true);
collector.join();
