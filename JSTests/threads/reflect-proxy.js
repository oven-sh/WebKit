//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

// Traps come and go, and move around in the handler.
let proxy = new Proxy({ x: 1 }, {});
const traps = { get: () => 1, has: () => true, ownKeys: () => ["x"], set: () => true };
race(1000, round => {
    const handler = {};
    proxy = new Proxy({ x: 1 }, handler);
    for (const name in traps) {
        handler[name] = traps[name];
        delete handler[name];
        handler["not " + name] = 0;
        handler[name] = traps[name];
    }
}, () => {
    shouldBe(proxy.x, 1);
    assert("x" in proxy);
    shouldBe(Object.keys(proxy).join(), "x");
    assert(Reflect.set(proxy, "x", 1));
});

whileReshaping(o => assert(Object.keys(new Proxy(o, Reflect)).includes("first")));

let revocable = Proxy.revocable(function () { }, {});
const operations = [p => p.x, p => p.x = 1, p => "x" in p, p => delete p.x, p => p(), p => new p, Object.keys, Object.getPrototypeOf, Object.isExtensible, Array.isArray, JSON.stringify];
let count = 0;
race(3000, () => {
    const { proxy, revoke } = revocable = Proxy.revocable(function () { }, {});
    revoke();
    shouldThrow(() => proxy.x, TypeError);
}, index => {
    if (index === 1)
        return revocable.revoke();
    try {
        operations[count++ % operations.length](revocable.proxy);
    } catch (error) {
        assert(error instanceof TypeError);
    }
});
