//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// What AsyncLocalStorage.prototype.run does.
function run(context, func) {
    const previous = $vm.asyncContext();
    $vm.setAsyncContext(context);
    try {
        return func();
    } finally {
        $vm.setAsyncContext(previous);
    }
}

// The current context is per thread.
run("main", () => {
    inParallel(4, index => {
        for (let i = 0; i < 2000; i++)
            run(index, () => shouldBe($vm.asyncContext(), index));
    });
    shouldBe($vm.asyncContext(), "main");
});

// A thread starts in that of its creator, and leaves none behind.
shouldBe(run("creator", () => new Thread(() => $vm.asyncContext())).join(), "creator");
new Thread(() => setTimeout(() => $vm.setAsyncContext("left"))).join();
shouldBe(new Thread(() => $vm.asyncContext()).join(), undefined);

// A reaction has the context in which it was registered, whichever thread runs it.
for (const how of ["resolve", "reject"]) {
    const deferred = Promise.withResolvers();
    const seen = [];
    const registrations = {
        then: record => deferred.promise.then(record, record),
        chained: record => deferred.promise.then().then(record, record),
        finally: record => deferred.promise.finally(record).catch(() => {}),
        all: record => Promise.allSettled([deferred.promise]).then(record),
        await: async record => { try { await deferred.promise; } catch { } await 1; record(); },
        generator: record => (async function* () { try { await deferred.promise; } catch { } record(); })().next(),
    };
    const register = context => {
        for (const [name, registration] of Object.entries(registrations))
            run(context, () => registration(() => seen.push({ name, expected: context, actual: $vm.asyncContext(), thread: Thread.current })));
    };
    register({});
    register(undefined);
    new Thread(register, {}).join();
    fullGC();

    const settler = new Thread(() => run("settler", () => {
        deferred[how]();
        drainMicrotasks();
        return $vm.asyncContext();
    }));
    shouldBe(settler.join(), "settler");
    drainMicrotasks();
    shouldBe(seen.length, 18);
    seen.forEach(({ name, expected, actual, thread }, i) => assert(actual === expected && thread === (i < 6 ? settler : Thread.current), name));
}

asyncTest(() => run("requester", async () => {
    const lock = new Lock, condition = new Condition, object = { key: 0 };
    const elsewhere = func => run("other", () => new Thread(func));
    const check = () => shouldBe($vm.asyncContext(), "requester");

    check(await elsewhere(() => {}).asyncJoin());

    const release = await lock.asyncHold();
    const held = lock.asyncHold(async () => {
        check();
        elsewhere(() => lock.hold(() => condition.notify()));
        check(await condition.asyncWait(lock));
    });
    elsewhere(release);
    check(await held);

    const { value } = Atomics.waitAsync(object, "key", 0);
    elsewhere(() => Atomics.notify(object, "key"));
    check(await value);
}));
