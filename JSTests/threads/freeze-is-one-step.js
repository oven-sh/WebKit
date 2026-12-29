//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Who sees that an object is not extensible any more finds it frozen or sealed. Whatever has to stop the other threads comes before that.
const makers = {
    "a class with an element": realm => realm.loadString("(class { })"),
    "a proxy of a class with an element": realm => {
        const target = realm.loadString("(class { })");
        return [target, new Proxy(target, { })];
    },
    "a global object with an element": realm => realm,
    "an arguments object with an element": realm => realm.loadString("(function () { return arguments; })('old')"),
    "an instance of Map with an element": realm => new realm.Map,
    "a RegExp that two threads have used": realm => realm.loadString("/a/g"),
    "a proxy of an ordinary object": realm => {
        const target = realm.loadString("({ x: 1 })");
        return [target, new Proxy(target, { })];
    },
};
for (const [name, make] of Object.entries(makers)) {
    for (const action of ["freeze", "seal"]) {
        for (let round = 0; round < 12; round++) {
            const realm = createGlobalObject();
            const made = make(realm);
            const [target, object] = Array.isArray(made) ? made : [made, made];
            const shared = { target, isRunning: 0 };
            const hasElement = name.endsWith("element");
            if (hasElement)
                target[0] = "old";
            for (let i = 0; i < 100; i++)
                target[`p${i}`] = i;
            realm.Object.create(target);
            const thread = new Thread(() => {
                const { target } = shared;
                if (target instanceof realm.RegExp) {
                    target.test("ba");
                    target.lastIndex = 0;
                }
                Atomics.store(shared, "isRunning", 1);
                while (Object.isExtensible(target)) { }
                const changes = [];
                if (hasElement) {
                    const ways = [() => Reflect.deleteProperty(target, 0), () => Reflect.defineProperty(target, 0, { get: () => "new" })];
                    for (const way of round & 1 ? ways : ways.reverse())
                        changes.push(way());
                }
                changes.push(Reflect.deleteProperty(target, "p99"), Reflect.defineProperty(target, "p98", { get: () => "new" }));
                if (action === "freeze")
                    changes.push(Reflect.set(target, "p97", "new"));
                return changes.join();
            });
            if (target instanceof realm.RegExp)
                target.test("ba");
            while (!Atomics.load(shared, "isRunning")) { }
            Object[action](object);
            const changes = thread.join();
            assert(!changes.includes("true"), `${action} ${name}: ${changes}`);
            if (hasElement)
                shouldBe(target[0], "old");
            shouldBe([target.p97, target.p98, target.p99].join(), "97,98,99");
        }
    }
}

// A request to terminate can arrive at any time.
for (const handler of [Object.create([]), Thread.restrict({ })]) {
    const proxy = new Proxy({ }, handler);
    for (let i = 0; i < 20; i++) {
        try {
            $vm.callWithTimeLimit(() => {
                for (;;)
                    Object.freeze(proxy);
            }, 1);
        } catch { }
    }
}
