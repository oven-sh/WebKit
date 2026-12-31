//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--maxJSThreads=3", "--jsThreadCarriers=8", "--jsThreadTimeSlice=100000")
load("./resources/harness.js", "caller relative");

// With a short time slice, a Thread that waits while the only VM has no core would get a second one.
for (let i = 0; i < 100; i++)
    shouldBe(new Thread(() => i).join(), i);
shouldBe($vm.numberOfThreadVMs(), 1);

for (let round = 0; round < 3; round++) {
    const latch = new Latch;
    // The limit is on VMs, which Threads share.
    const threads = [0, 1, 2].map(() => new Thread(() => latch.wait()));
    inParallel(10, () => {});
    latch.open();
    threads.forEach(thread => thread.join());
}
shouldBe($vm.numberOfThreadVMs(), 3);
