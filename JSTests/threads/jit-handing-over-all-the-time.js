//@ skip unless $hostOS == "linux"
//@ $skipModes.merge([:default, :no_jit_destroy_vm, :small_heap, :collect_continuously]) # They have no JIT, and so no owners.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=3")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A thread whose new objects are always taken stops giving them its tag, and goes on owning its others.
if (!$vm.ownsNewObjects()) {
    print("There are no owners where membarrier() is refused.");
    quit();
}

const box = { object: { isDone: 0 } }, own = { count: 0 };
function produce() {
    box.object = { isDone: 0 };
    for (let i = 0; i < 100; ++i)
        ++own.count;
    return currentTier();
}
noInline(produce);
shouldReachTier("the producer", produce);

// They take turns, so that each object is taken on one core too.
const turn = new Int32Array(new SharedArrayBuffer(4));
function pass(to) {
    Atomics.store(turn, 0, to);
    Atomics.notify(turn, 0);
}
function waitFor(own) {
    while (Atomics.wait(turn, 0, 1 - own) !== "not-equal") { }
}

const consumer = new Thread(() => {
    for (; waitFor(1), box.object; pass(0))
        Atomics.store(box.object, "isDone", 1);
});
try {
    for (let seen = 0, deadline = preciseTime() + 60; seen < 100; pass(1), waitFor(0)) {
        produce();
        seen = !$vm.ownsNewObjects() && $vm.isUsedWithoutLock(own) === "owned" ? seen + 1 : 0;
        assert(preciseTime() < deadline, "it locks all or nothing");
    }
} finally {
    box.object = null;
    pass(1);
    consumer.join();
}
