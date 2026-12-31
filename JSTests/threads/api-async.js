//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// join() waits for the thread's microtasks, timers and tickets.
{
    const log = [];
    const result = new Thread(() => {
        setTimeout(() => {
            log.push("timer");
            new Lock().asyncHold(() => log.push("hold")).then(() => new Thread(() => {}).asyncJoin()).then(() => log.push("join"));
        }, 1);
        Promise.resolve().then(() => log.push("microtask"));
        return "returned";
    }).join();
    shouldBe(result, "returned");
    shouldBe(log.join(), "microtask,timer,hold,join");
}

// Even if its function has thrown.
{
    let didRun = false;
    shouldThrow(() => new Thread(() => { setTimeout(() => { didRun = true; }); throw new RangeError; }).join(), RangeError);
    assert(didRun);
}

// A thread drains its own queue, and no other.
{
    let didRunOnMain = false;
    Promise.resolve().then(() => { didRunOnMain = true; });
    const logs = inParallel(4, () => {
        const thread = Thread.current, log = [];
        for (let i = 0; i < 500; i++)
            Promise.resolve().then(() => log.push(Thread.current === thread && i));
        return log;
    });
    assert(logs.every(log => log.length === 500 && log.every((value, i) => value === i)));
    assert(!didRunOnMain);
}

// Reactions run on the thread that adds them or, if that has ended, on the one that settles the promise.
for (const how of ["resolve", "reject"]) {
    const deferred = Promise.withResolvers();
    const ranOn = [];
    const record = () => ranOn.push(Thread.current);
    const register = () => {
        deferred.promise.then(record, record);
        (async () => { try { await deferred.promise; } catch { } record(); })();
    };
    register();
    new Thread(register).join();
    shouldBe(ranOn.length, 0);
    const settler = new Thread(deferred[how]);
    settler.join();
    shouldBe(ranOn.length, 2);
    drainMicrotasks();
    shouldBe(ranOn.map(thread => thread.id).join(), [settler.id, settler.id, 0, 0].join());

    // On one that has settled, they run where they are registered.
    const late = new Thread(register);
    late.join();
    assert(ranOn[4] === late && ranOn[5] === late);
}

// then() against resolve(): every reaction runs once, and all see one value.
{
    const rounds = 2000;
    const deferreds = Array.from({ length: rounds }, () => ({ ...Promise.withResolvers(), calls: 0, first: null, second: null }));
    inParallel(4, index => {
        for (const deferred of deferreds) {
            if (index < 2)
                deferred.promise.then(value => { deferred[index ? "first" : "second"] = value; Atomics.add(deferred, "calls", 1); });
            else
                deferred.resolve(index);
        }
    });
    assert(deferreds.every(({ calls, first, second }) => calls === 2 && first >= 2 && first === second));
}

asyncTest(async () => {
    const error = new RangeError;

    // asyncJoin() does not block, and settles on the thread that called it.
    const latch = new Latch;
    const thread = new Thread(() => { latch.wait(); return error; });
    const promise = thread.asyncJoin();
    const joiner = new Thread(async () => { const promise = thread.asyncJoin(); latch.open(); await promise; return Thread.current; });
    shouldBe(await promise, error);
    shouldBe(Thread.current.id, 0);
    shouldBe(await joiner.asyncJoin(), joiner);
    shouldBe(await thread.asyncJoin(), error);
    shouldBe(thread.join(), error);
    shouldBe(await shouldReject(new Thread(() => { throw error; }).asyncJoin(), RangeError), error);
    await shouldReject(Thread.current.asyncJoin(), Error);
    await shouldReject(new Thread(() => Thread.current.asyncJoin()).asyncJoin(), Error);

    // An async function. Its rejection is the joiner's to handle.
    let unhandled = 0;
    setUnhandledRejectionCallback(() => { unhandled++; });
    const sleeper = new Thread(async () => { await new Promise(resolve => setTimeout(resolve, 1)); return Thread.current; });
    assert(sleeper.join() instanceof Promise);
    shouldBe(await sleeper.asyncJoin(), sleeper);
    shouldBe(await shouldReject(new Thread(async () => { throw error; }).asyncJoin(), RangeError), error);
    shouldBe(await shouldReject(new Thread(async () => { await 1; throw error; }).asyncJoin(), RangeError), error);
    shouldBe(unhandled, 0);
    new Thread(() => { Promise.reject(error); }).join();
    shouldBe(unhandled, 1);

    // Once join() has returned the promise, it is like that of any other call.
    const nextTask = () => new Promise(resolve => setTimeout(resolve));
    for (const fail of [async () => { throw error; }, async () => { await nextTask(); throw error; }, () => Promise.reject(error)]) {
        for (const [expected, use] of [
            [1, thread => { thread.join(); thread.join(); }],
            [0, thread => shouldReject(thread.join(), RangeError)],
            [0, thread => { thread.join(); return shouldReject(thread.asyncJoin(), RangeError); }],
            [0, thread => { const promise = thread.asyncJoin(); thread.join(); return shouldReject(promise, RangeError); }],
        ]) {
            unhandled = 0;
            await use(new Thread(fail));
            await nextTask();
            shouldBe(unhandled, expected);
        }
    }

    // The thread stays for what its function awaits, which a third one settles.
    const deferred = Promise.withResolvers();
    const waiting = new Thread(async () => { await deferred.promise; return Thread.current; });
    setTimeout(() => new Thread(deferred.resolve), 1);
    shouldBe(await waiting.asyncJoin(), waiting);
    shouldBe(Thread.current.id, 0);
});

// The shell waits for a thread that nobody joins.
asyncTestStart(1);
new Thread(() => setTimeout(asyncTestPassed, 50));
