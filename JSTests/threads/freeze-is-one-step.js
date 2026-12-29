//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--usePlainStoresWithThreads=1")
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
    "an Error": realm => realm.loadString("new Error"),
    "a RegExp that two threads have used": realm => realm.loadString("/a/g"),
    "a proxy of an ordinary object": realm => {
        const target = realm.loadString("({ x: 1 })");
        return [target, new Proxy(target, { })];
    },
};
const storeIntoX = (object, value) => { object.x = value; };
noInline(storeIntoX);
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
            // Code stores into `x` without a lock only while the object has no heir.
            const isOrdinary = name.endsWith("ordinary object");
            if (!isOrdinary)
                realm.Object.create(target);
            const thread = new Thread(() => {
                const { target } = shared;
                if (target instanceof realm.RegExp) {
                    target.test("ba");
                    target.lastIndex = 0;
                }
                if (isOrdinary) {
                    for (let i = 0; i < 2e4; i++)
                        storeIntoX(target, i);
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

// An object that is frozen for nothing, or whose freezing is refused, does not make the arrays of its realm slow.
const harmless = {
    "a prototype without elements, twice": `Object.freeze(Array.prototype); Object.freeze(Array.prototype);`,
    "seal, then freeze": `Object.seal(Array.prototype); Object.freeze(Array.prototype);`,
    "an empty array as a prototype": `function List() { } List.prototype = []; new List; Object.freeze(List.prototype); Object.freeze(List.prototype);`,
    "a base class whose element was deleted": `class Base { } Base[0] = 1; class Derived extends Base { } delete Base[0]; Object.freeze(Base);`,
    "empty arguments as a prototype": `(function () { Object.create(arguments); Object.freeze(arguments); })();`,
    "arguments without their elements": `(function () { Object.create(arguments); delete arguments[0]; Object.freeze(arguments); })(1);`,
    "a trap that refuses": `const array = [1, 2, 3]; Object.create(array); try { Object.freeze(new Proxy(array, { preventExtensions: () => false })); } catch { }`,
    "a trap of a class that refuses": `const array = [1, 2, 3]; Object.create(array); try { Object.seal(new Proxy(array, new class { preventExtensions() { return false; } })); } catch { }`,
    "a revoked proxy": `const array = [1, 2, 3]; Object.create(array); const { proxy, revoke } = Proxy.revocable(array, { }); revoke(); try { Object.freeze(proxy); } catch { }`,
};
for (const [name, source] of Object.entries(harmless)) {
    const realm = createGlobalObject();
    realm.loadString(source);
    shouldBe(`${name}: ${$vm.isHavingABadTime(realm)}`, `${name}: false`);
}
{
    const realm = createGlobalObject();
    const array = realm.loadString("const array = [1, 2, 3]; Object.create(array); array");
    const proxy = new Thread(() => Thread.restrict(new Proxy(array, { }))).join();
    shouldThrow(() => Object.freeze(proxy), Error);
    shouldBe($vm.isHavingABadTime(realm), false);
    Object.freeze(new Proxy(array, { preventExtensions: undefined }));
    shouldBe(Object.isFrozen(array), true);
}

// The global object gets its first heir meanwhile.
for (let round = 0; round < 40; round++) {
    const realm = createGlobalObject();
    realm[0] = "old";
    for (let i = 0; i < 100; i++)
        realm[`p${i}`] = i;
    const shared = { isRunning: 0 };
    const thread = new Thread(() => {
        Atomics.store(shared, "isRunning", 1);
        while (Object.isExtensible(realm)) { }
        Object.create(realm);
        return delete realm[0];
    });
    while (!Atomics.load(shared, "isRunning")) { }
    Object.freeze(realm);
    shouldBe(thread.join(), false);
    shouldBe(Object.isFrozen(realm), true);
}

// The RegExp becomes one whose lastIndex other threads store meanwhile.
for (let round = 0; round < 40; round++) {
    const regExp = createGlobalObject().loadString("const regExp = /b/; regExp[0] = 1; Object.create(regExp); regExp");
    for (let i = 0; i < 100; i++)
        regExp[`p${i}`] = i;
    const shared = { isRunning: 0 };
    const thread = new Thread(() => {
        regExp.test("ab");
        Atomics.store(shared, "isRunning", 1);
        try {
            regExp.compile("a", "g");
            regExp.test("ab");
        } catch { }
        while (Object.isExtensible(regExp)) { }
        return delete regExp.p99;
    });
    regExp.test("ab");
    while (!Atomics.load(shared, "isRunning")) { }
    for (let spins = round; spins--;)
        Atomics.load(shared, "isRunning");
    Object.freeze(regExp);
    shouldBe(thread.join(), false);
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
