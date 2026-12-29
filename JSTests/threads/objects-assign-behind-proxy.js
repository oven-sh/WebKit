//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Object.assign() locks the target and then the proxy. A store to an accessor that locked them the other way round would make it let go halfway.
function countTornCopies(target, store) {
    Object.assign(target, { a: 0, b: 0 });
    const proxy = new Proxy(target, { });
    store(proxy);
    const shared = { started: 0, isDone: false };
    const repeat = step => new Thread(() => {
        Atomics.add(shared, "started", 1);
        while (!Atomics.load(shared, "isDone"))
            step();
    });

    let torn = 0;
    const threads = [
        repeat(() => store(proxy)),
        repeat(() => {
            const copy = { ...target };
            if (copy.a !== copy.b)
                torn++;
        }),
    ];
    while (Atomics.load(shared, "started") < threads.length) { }
    for (let i = 0, end = Date.now() + 60; Date.now() < end; i++)
        Object.assign(proxy, { a: i, b: i });
    Atomics.store(shared, "isDone", true);
    for (const thread of threads)
        thread.join();
    return torn;
}

const tornByNativeSetter = countTornCopies(Object.create(RegExp), proxy => shouldThrow(() => { proxy.input = ""; }, TypeError));
const tornBySetter = countTornCopies(Object.create({ set setter(value) { } }), proxy => { proxy.setter = 1; });
shouldBe([tornByNativeSetter, tornBySetter].join(), "0,0");
