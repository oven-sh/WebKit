//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

function shouldBeTerminationError(error) {
    shouldBe(Object.getPrototypeOf(error), Error.prototype);
    shouldBe(error.message, "Thread was terminated");
}

const heldByMain = new Lock, heldByThread = new Lock, condition = new Condition;
const never = { value: 0 };
const published = Promise.withResolvers();
const escapes = [];
const finished = new Thread(() => 1);
finished.join();

// Each calls ready() just before it gets stuck.
const bodies = {
    loop: ready => { ready(); for (;;) { } },
    allocation: ready => { ready(); for (;;) new Array(100); },
    holding: ready => heldByThread.hold(() => { ready(); for (;;) { } }),
    hold: ready => { ready(); heldByMain.hold(() => escapes.push("hold")); },
    wait: ready => { const lock = new Lock; lock.hold(() => { ready(); for (;;) condition.wait(lock); }); },
    atomicsWait: ready => { ready(); Atomics.wait(never, "value", 0); },
    typedArrayWait: ready => { ready(); Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0); },
    join: ready => { const child = new Thread(() => { for (;;) { } }); ready(); for (;;) try { child.join(); } catch { } },
    timeLimit: ready => { ready(); for (;;) try { $vm.callWithTimeLimit(() => { for (;;) { } }, 0.1); } catch { } },
    queuedMicrotask: ready => {
        published.promise.then(() => escapes.push("microtask"));
        published.resolve("published");
        ready();
        for (;;) { }
    },
};
const eventLoops = {
    timer: ready => { setTimeout(() => escapes.push("timer"), 1e9); ready(); },
    inTimer: ready => { setTimeout(() => { ready(); for (;;) { } }); },
    microtasks: async ready => { ready(); for (;;) await 1; },
    asyncHold: ready => { heldByMain.asyncHold(() => escapes.push("asyncHold")); ready(); },
    asyncWait: ready => { const lock = new Lock; lock.hold(() => condition.asyncWait(lock)).then(() => escapes.push("asyncWait")); ready(); },
    waitAsync: ready => { Atomics.waitAsync(never, "value", 0, 1e9).value.then(() => escapes.push("waitAsync")); ready(); },
};

function start(body) {
    const latch = new Latch;
    const thread = new Thread(body, () => latch.open());
    latch.wait();
    return thread;
}

// All of them end, whatever they are doing, and none can catch it.
const joins = [];
for (const group of [bodies, eventLoops]) {
    heldByMain.hold(() => {
        const threads = Object.entries(group).map(([name, body]) => start(group === eventLoops ? body : ready => {
            try {
                body(ready);
            } finally {
                escapes.push(name);
            }
        }));
        joins.push(shouldReject(threads[0].asyncJoin(), Error));
        $vm.terminateThreads();
        for (const thread of threads)
            shouldBeTerminationError(shouldThrow(() => thread.join(), Error));
    });

    // A thread can be started again once all have ended, including those that nobody here can join.
    for (;; sleepSeconds(0.001)) {
        try {
            shouldBe(new Thread(() => 2).join(), 2);
            break;
        } catch (error) {
            assert(error instanceof RangeError, error);
        }
    }
}

shouldBe(finished.join(), 1);
shouldBe(heldByThread.hold(() => 1), 1);
shouldBe(new Thread(() => heldByMain.hold(() => 1)).join(), 1);
shouldBe(condition.notifyAll(), 0);
shouldBe(Atomics.notify(never, "value"), 0);
fullGC();

// A time limit is not a termination. It interrupts a wait, and leaves the other threads alone.
{
    const latch = new Latch;
    const isHeld = new Latch;
    const bystander = new Thread(() => heldByThread.hold(() => { isHeld.open(); latch.wait(); return "alive"; }));
    isHeld.wait();
    const lock = new Lock;
    const timeOut = () => {
        for (const block of [() => { for (;;) { } }, () => bystander.join(), () => heldByThread.hold(() => {}), () => lock.hold(() => condition.wait(lock)), () => latch.wait()])
            shouldThrow(() => $vm.callWithTimeLimit(block, 2), RangeError);
    };
    timeOut();
    new Thread(timeOut).join();
    latch.open();
    shouldBe(bystander.join(), "alive");
    shouldBe(heldByThread.hold(() => lock.hold(() => condition.notify())), 0);
}

asyncTest(async () => {
    (await Promise.all(joins)).forEach(shouldBeTerminationError);
    shouldBe(await published.promise, "published");
    shouldBe(await heldByMain.asyncHold(() => 1), 1);
    shouldBe(escapes.join(), "");
});
