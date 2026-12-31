//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--maxJSThreads=4", "--jsThreadCarriers=4", "--jsThreadTimeSlice=4000")
load("./resources/harness.js", "caller relative");

// A Thread waits for the only VM, which has no Thread but is busy with sweeping. It gets no second VM until it has waited for 500 time slices.
let isSleeping = false;
for (let attempt = 0; attempt < 5 && !isSleeping; attempt++) {
    new Thread(() => { $vm.createObjectThatSleepsWhenDestroyed(700); }).join();
    fullGC();
    const deadline = performance.now() + 2000;
    while (!(isSleeping = !!$vm.numberOfObjectsSleepingInDestructor()) && performance.now() < deadline)
        sleepSeconds(0.001);
}
shouldBe(isSleeping, true);
shouldBe($vm.numberOfThreadVMs(), 1);
shouldBe(new Thread(() => 42).join(), 42);
shouldBe($vm.numberOfThreadVMs(), 1);
