//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const holds = $vm.holdsAnyLock;

function isHeld(lock) {
    try {
        return lock.hold(() => false);
    } catch {
        return true;
    }
}

async function test() {
    const a = new Lock, b = new Lock, condition = new Condition;
    const notifyUnder = lock => new Thread(() => lock.asyncHold(() => { condition.notifyAll(); }));

    for (let i = 0; i < testLoopCount; i++) {
        shouldBe(holds(), false);
        shouldBe(a.hold(() => b.hold(holds) && holds()), true);
    }
    shouldThrow(() => a.hold(() => { throw new RangeError; }), RangeError);
    shouldBe(holds(), false);
    a.hold(() => {
        shouldBe(new Thread(holds).join(), false);
        notifyUnder(a);
        condition.wait(a);
        shouldBe(holds(), true);
    });

    let pending = a.asyncHold(holds);
    shouldBe(holds(), false);
    shouldBe(await pending, true);
    shouldBe(holds(), false);
    await a.asyncHold(() => { throw new RangeError; }).catch(() => { });
    shouldBe(holds(), false);
    await a.asyncHold(async () => {
        await b.asyncHold(async () => { await 1; });
        shouldBe(holds(), true);
        shouldBe(new Thread(holds).join(), false);
    });
    shouldBe(holds(), false);

    // Another thread releases it, and a second release does not end the next hold.
    const stale = await a.asyncHold();
    new Thread(stale).join();
    shouldBe(holds(), false);
    let release = await a.asyncHold();
    shouldThrow(stale, Error);
    shouldBe(holds(), true);

    // Another thread has an asynchronous hold during each wait.
    notifyUnder(a);
    condition.wait(a);
    shouldBe(holds(), true);
    pending = condition.asyncWait(a);
    shouldBe(holds(), false);
    notifyUnder(a);
    await pending;
    shouldBe(holds(), true);
    release();
    shouldBe(holds(), false);

    a.hold(() => {
        pending = condition.asyncWait(a);
        shouldBe(holds(), false);
    });
    notifyUnder(a);
    release = await pending;
    shouldBe(holds(), true);
    release();
    shouldBe(holds(), false);
}

asyncTest(async () => {
    await test();

    const lock = new Lock;
    const interrupt = func => { try { $vm.callWithTimeLimit(func, 2); } catch { } };
    interrupt(() => lock.hold(() => { for (;;); }));
    shouldBe(holds(), false);
    lock.hold(() => {
        interrupt(() => new Lock().hold(() => { for (;;); }));
        shouldBe(holds(), true);
    });
    await lock.asyncHold();
    while (isHeld(lock))
        interrupt(() => new Condition().wait(lock));
    shouldBe(holds(), false);

    await Promise.all(inParallel(4, test));
});
