//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Object.freeze() is one step for other threads, also where it first has to stop them, and behind a Proxy that has no trap for it.
const ways = {
    "the object": realm => realm,
    "a proxy": realm => new Proxy(realm, { }),
    "two proxies": realm => new Proxy(new Proxy(realm, { get: Reflect.get }), { }),
    "a trap that is undefined": realm => new Proxy(realm, { ownKeys: undefined }),
    "an instance of a class": realm => new Proxy(realm, new class extends Map { }),
    "an array": realm => new Proxy(realm, []),
    "a proxy as the handler": realm => new Proxy(realm, new Proxy({ }, { })),
    "a restricted handler": realm => new Proxy(realm, Thread.restrict({ })),
};
for (const [name, wrap] of Object.entries(ways)) {
    for (let round = 0; round < 30; round++) {
        const realm = createGlobalObject();
        realm.loadString("var variable = 0;");
        for (let i = 0; i < 50; i++)
            realm[`before${i}`] = i;
        const shared = { started: 0 };
        const thread = new Thread(() => {
            Atomics.store(shared, "started", 1);
            // If the object refuses a new property, then everything else is frozen too.
            for (let i = 0; ; i++) {
                if (!Reflect.defineProperty(realm, `new${i & 7}`, { value: i, configurable: true, writable: true }))
                    break;
                delete realm[`new${i & 7}`];
            }
            return Reflect.deleteProperty(realm, "before49") || Reflect.set(realm, "before48", -1) || Reflect.set(realm, "variable", -1);
        });
        while (!Atomics.load(shared, "started")) { }
        for (let spins = round * 4; spins--;)
            Atomics.load(shared, "started");
        Object.freeze(wrap(realm));
        assert(!thread.join(), `${name}: changed in the middle of Object.freeze()`);
        shouldBe([realm.before48, realm.before49, realm.variable].join(), "48,49,0");
    }
}
