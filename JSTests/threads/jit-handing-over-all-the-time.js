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

const consumer = new Thread(() => {
    for (let object; object = box.object;)
        Atomics.store(object, "isDone", 1);
});
try {
    for (let seen = 0, deadline = preciseTime() + 60; seen < 100; produce()) {
        seen = !$vm.ownsNewObjects() && $vm.isUsedWithoutLock(own) === "owned" ? seen + 1 : 0;
        assert(preciseTime() < deadline, "it locks all or nothing");
    }
} finally {
    box.object = null;
    consumer.join();
}
