//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Object.assign() holds the lock of the target. A store through the proxy must not make it let go halfway.
function countTornCopies(target, store, milliseconds = 60, between = { }) {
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
    for (let i = 0, end = Date.now() + milliseconds; Date.now() < end; i++)
        Object.assign(proxy, { a: i, ...between, b: i });
    Atomics.store(shared, "isDone", true);
    for (const thread of threads)
        thread.join();
    return torn;
}

const tornByNativeSetter = countTornCopies(Object.create(RegExp), proxy => shouldThrow(() => { proxy.input = ""; }, TypeError));
const tornBySetter = countTornCopies(Object.create({ set setter(value) { } }), proxy => { proxy.setter = 1; });
shouldBe([tornByNativeSetter, tornBySetter].join(), "0,0");

const tornByValue = countTornCopies({ }, proxy => Reflect.set(proxy, "value", 1), 300);
// This setter locks the proxy.
const tornAtNativeSetter = countTornCopies(Object.create($vm.createStaticCustomAccessor()), proxy => { proxy.value = 1; }, 100, { testStaticAccessor: 1 });
shouldBe([tornByValue, tornAtNativeSetter].join(), "0,0");
