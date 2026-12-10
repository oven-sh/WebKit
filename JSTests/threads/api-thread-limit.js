//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--maxJSThreads=3")
load("./resources/harness.js", "caller relative");

for (let i = 0; i < 100; i++)
    shouldBe(new Thread(() => i).join(), i);
shouldBe($vm.numberOfThreadVMs(), 1);

for (let round = 0; round < 3; round++) {
    const latch = new Latch;
    const threads = [0, 1, 2].map(() => new Thread(() => latch.wait()));
    shouldThrow(() => new Thread(() => {}), RangeError);
    latch.open();
    threads.forEach(thread => thread.join());
}
shouldBe($vm.numberOfThreadVMs(), 3);
