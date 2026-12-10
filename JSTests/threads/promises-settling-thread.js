//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/promises.js", "caller relative");

// Reactions run on the thread that settles the promise, before that thread can be joined.
for (const how of ["resolve", "reject"]) {
    const deferred = Promise.withResolvers();
    const log = [];
    const note = what => () => { log.push(`${what}@${Thread.current.id}`); };
    deferred.promise.then(note("then"), note("then"));
    deferred.promise.finally(note("finally")).catch(() => { });
    (async () => {
        const local = { kept: true };
        try {
            await deferred.promise;
        } catch { }
        note("await")();
        await null;
        note(`kept ${local.kept}`)();
    })();
    const thread = new Thread(deferred[how]);
    thread.join();
    shouldBe(log.join(), ["then", "finally", "await", "kept true"].map(what => `${what}@${thread.id}`).join());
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

// A function outlives every thread that it has run on.
{
    const steps = times(8, () => Promise.withResolvers());
    const result = new Thread(async () => {
        const seen = [];
        for (const step of steps) {
            const { id } = await step.promise;
            shouldBe(id, Thread.current.id);
            seen.push({ id });
        }
        return seen.map(entry => entry.id).join();
    }).join();
    const ids = steps.map(step => {
        fullGC();
        return new Thread(() => { step.resolve({ id: Thread.current.id }); return Thread.current.id; }).join();
    });
    shouldBe(outcomeOf(result).value, ids.join());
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
