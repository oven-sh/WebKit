//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/promises.js", "caller relative");

// Reactions run on the thread that adds them. If that has ended they run on the one that settles, before it can be joined.
for (const [how, adderHasEnded] of [["resolve", false], ["reject", false], ["resolve", true], ["reject", true]]) {
    const deferred = Promise.withResolvers();
    const log = [];
    const note = what => () => { log.push(`${what}@${Thread.current.id}`); };
    const add = async () => {
        deferred.promise.then(note("then"), note("then"));
        deferred.promise.finally(note("finally")).catch(() => { });
        const local = { kept: true };
        try {
            await deferred.promise;
        } catch { }
        note("await")();
        await null;
        note(`kept ${local.kept}`)();
    };
    if (adderHasEnded)
        new Thread(() => void add()).join();
    else
        add();
    const thread = new Thread(deferred[how]);
    thread.join();
    shouldBe(log.length, adderHasEnded ? 4 : 0);
    drainMicrotasks();
    shouldBe(log.join(), ["then", "finally", "await", "kept true"].map(what => `${what}@${adderHasEnded ? thread.id : 0}`).join());
}

// A reaction to a promise that is already settled runs on the thread that adds it.
{
    const settled = Promise.resolve(1);
    for (const result of inParallel(4, async () => { const before = Thread.current; await settled; return Thread.current === before; }))
        shouldBe(outcomeOf(result).value, true);
}

// No thread runs another thread's jobs.
{
    let ranOn = null;
    Promise.resolve().then(() => { ranOn = Thread.current; });
    new Thread(async () => { await null; drainMicrotasks(); }).join();
    shouldBe(ranOn, null);
    drainMicrotasks();
    shouldBe(ranOn, Thread.current);
}

// A function that no thread awaits outlives every thread that it has run on.
{
    const steps = times(8, () => Promise.withResolvers());
    const wander = async () => {
        const seen = [];
        for (const step of steps) {
            const { id } = await step.promise;
            shouldBe(id, Thread.current.id);
            seen.push({ id });
        }
        return seen.map(entry => entry.id).join();
    };
    const [result] = new Thread(() => [wander()]).join();
    const ids = steps.map(step => {
        fullGC();
        return new Thread(() => { step.resolve({ id: Thread.current.id }); return Thread.current.id; }).join();
    });
    shouldBe(outcomeOf(result).value, ids.join());
}

// A Thread stays while its function is awaiting. Only its mailbox refers to what it is sent while it is blocked.
for (const collect of [edenGC, fullGC]) {
    const resolvers = [], added = new Latch, sent = new Latch, last = Promise.withResolvers();
    const thread = new Thread(async () => {
        const sums = times(100, async i => {
            const local = [i];
            return (await new Promise(resolve => resolvers.push(resolve)))[0] + local[0] + Thread.current.id;
        });
        added.open();
        sent.wait();
        await last.promise;
        return Promise.all(sums);
    });
    added.wait();
    fullGC();
    resolvers.splice(0).forEach((resolve, i) => resolve([i]));
    collect();
    times(2000, i => new Promise(() => { }).then(() => [i], () => { }));
    sent.open();
    new Thread(last.resolve);
    shouldBe(outcomeOf(thread.join()).value.join(), times(100, i => 2 * i + thread.id).join());
}

// A blocked thread runs no callbacks, but nobody needs it for a step without one.
{
    const { promise, resolve } = Promise.withResolvers();
    const passedOn = Promise.all([Promise.race([promise.then()]), (async () => promise)()]);
    const doubled = promise.then(value => 2 * value);
    const results = new Thread(async () => (resolve(1), await passedOn)).join();
    const thread = new Thread(async () => await doubled);
    assert(shouldThrow(() => thread.join(), Error).message.startsWith("Deadlock"));
    shouldBe(outcomeOf(results).value.join(), "1,1");
    shouldBe(outcomeOf(thread.join()).value, 2);
}

// A rejection that nobody handles is reported once, by the thread that rejected.
{
    const reports = [];
    setUnhandledRejectionCallback((promise, reason) => reports.push(`${reason}@${Thread.current.id}`));
    const unhandled = Promise.withResolvers();
    const handled = Promise.withResolvers();
    const thread = new Thread(() => {
        unhandled.reject("unhandled");
        handled.reject("handled");
        new Thread(() => { handled.promise.catch(() => { }); }).join();
    });
    thread.join();
    drainMicrotasks();
    shouldBe(reports.join(), `unhandled@${thread.id}`);
}
