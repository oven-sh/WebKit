//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useConcurrentGC=1", "--jsThreadCarriers=2", "--jsThreadSpareCarriers=0", "--jsThreadStacksPerCarrier=1", "--scribbleFreeCells=1")
load("./resources/harness.js", "caller relative");

// As in gc-buffers-of-copied-frames.js, but the Threads take turns while the collector marks.
const nodes = Array.from({ length: 200000 }, (_, i) => ({ value: { i } }));
const state = { running: 40, turnsWhileMarking: 0 };
const deadline = preciseTime() + 60;
const threads = Array.from({ length: state.running }, () => new Thread(() => {
    while (Atomics.load(state, "turnsWhileMarking") < 4000) {
        assert(preciseTime() < deadline, "the threads did not run during marking");
        const objects = $vm.sleepWithArgumentBuffer(0.2, 40);
        Atomics.add(state, "turnsWhileMarking", +$vm.isMarking());
        objects.forEach((object, index) => shouldBe(object.index, index));
    }
    Atomics.sub(state, "running", 1);
}));
while (Atomics.load(state, "running") && preciseTime() < deadline)
    fullGC();
threads.forEach(thread => thread.join());
shouldBe(nodes.length, 200000);
