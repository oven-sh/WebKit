//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/freezing.js", "caller relative");

// Object.freeze() and Object.seal() stop the other threads for the first element of a prototype, and let go of its lock for that.
// Another thread changes that element meanwhile. If it succeeds, the change is still there afterwards, and the first thread gets no error.
const behind = handler => target => new Proxy(target, handler);
const makers = {
    "a class": ["(class { })"],
    "a Map": ["new Map"],
    "a RegExp": ["/a/g"],
    "the global object": ["globalThis"],
    "a Proxy of a class": ["(class { })", behind({ })],
    "a Proxy of an array": ["[]", behind({ })],
    "a Proxy of a RegExp": ["/a/g", behind({ })],
    "a Proxy of arguments": ["(function () { return arguments; })(1)", behind({ })],
    "a Proxy of the global object": ["globalThis", behind({ })],
    "a Proxy of a Proxy": ["({ })", target => new Proxy(new Proxy(target, { get: Reflect.get }), { })],
    "a trap that is undefined": ["({ })", behind({ defineProperty: undefined })],
    "a preventExtensions trap": ["({ })", behind(new class { preventExtensions(target) { return Reflect.preventExtensions(target); } })],
    "a getOwnPropertyDescriptor trap": ["({ })", behind({ getOwnPropertyDescriptor: Reflect.getOwnPropertyDescriptor })],
    "a restricted handler": ["({ })", behind(Thread.restrict({ }))],
    "an array as the handler": ["({ })", behind([])],
    "a Proxy as the handler": ["({ })", behind(new Proxy({ }, { }))],
    "an heir of a Proxy as the handler": ["({ })", behind(Object.create(new Proxy({ }, { })))],
};

function race(source, wrap, action, change) {
    const realm = createGlobalObject();
    const target = realm.loadString(source);
    target[0] = "old";
    // These only wait for the stop if the element is in a sparse map.
    const definesValue = change === "store to a receiver" || change === "value alone";
    if (definesValue)
        Object.defineProperty(target, 0, { enumerable: false, writable: true });
    realm.Object.create(target);
    const object = wrap(target);
    const run = () => ({ isAccepted: changes[change].run(target, 0), hasBegun: !Object.isExtensible(target) });
    let thread;
    const hasWaited = withStopsHeldUp(200, release => {
        // A definition needs the same stop, so its thread has to be the first to ask for it.
        const first = change === "accessor" || definesValue ? started(run) : null;
        if (first)
            pause(10);
        thread = started(() => {
            while (Object.isExtensible(target))
                pause(1);
            // Until the traps have returned.
            pause(5);
            const result = !first && run();
            release();
            return first ? first.join() : result;
        });
        Object[action](object);
    });
    const { isAccepted, hasBegun } = thread.join();
    const expected = isAccepted ? changes[change].state : "value old";
    shouldBe(`${change}: ${stateOf(target, 0)}`, `${change}: ${expected}`);
    shouldHaveLevel(action, target);
    // Without a Proxy the stop comes first, and there is no middle.
    return (isAccepted && hasBegun) || (object === target && hasWaited);
}

for (const [name, [source, wrap = target => target]] of Object.entries(makers)) {
    testCase(`${name}: freeze, write`, () => {
        for (const change of ["store", "store to a receiver", "value alone", "accessor"])
            untilAccepted(1, 10, () => race(source, wrap, "freeze", change));
    });
    for (const action of ["freeze", "seal"])
        testCase(`${name}: ${action}, delete`, () => untilAccepted(1, 10, () => race(source, wrap, action, "delete")));
}
shouldBe(failedCases, 0);
