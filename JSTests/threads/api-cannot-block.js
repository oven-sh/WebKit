//@ requireOptions("--useJSThreads=1", "--can-block-is-false")
load("./resources/harness.js", "caller relative");

asyncTest(async () => {
    const lock = new Lock, isHeld = new Latch, mayRelease = new Latch;
    shouldBe(lock.hold(() => 1), 1);
    lock.hold(() => shouldThrow(() => new Condition().wait(lock), TypeError));
    shouldThrow(() => isHeld.wait(), TypeError);

    const thread = new Thread(() => lock.hold(() => { isHeld.open(); mayRelease.wait(); return 2; }));
    await Atomics.waitAsync(isHeld, "isOpen", false).value;
    shouldThrow(() => thread.join(), TypeError);
    shouldThrow(() => lock.hold(() => {}), TypeError);

    const held = lock.asyncHold(() => 3);
    mayRelease.open();
    shouldBe(await held, 3);
    shouldBe(await thread.asyncJoin(), 2);
    shouldBe(thread.join(), 2);
});
