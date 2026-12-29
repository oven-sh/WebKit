//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Object.freeze() stops the other threads for the variables before it changes anything. This global object has no element and no getter
// that runs JavaScript, so nobody finds it half frozen.
for (let round = 0; round < 60; round++) {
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
    Object.freeze(realm);
    assert(!thread.join(), "changed in the middle of Object.freeze()");
    shouldBe([realm.before48, realm.before49, realm.variable].join(), "48,49,0");
}
