//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// While one thread freezes or seals an object, another changes it. Each change that succeeds is still there afterwards, and the first thread gets no error.
// Through a Proxy, every property is a step of its own. So most of these changes do succeed then.
const proxied = handler => target => [target, new Proxy(target, handler)];
const make = (source, wrap = target => [target, target]) => realm => wrap(realm.loadString(source));
const makers = {
    "a class": make("(class { })"),
    "a Proxy of a class": make("(class { })", proxied({ })),
    "a Proxy of a Proxy": make("(class { })", target => [target, new Proxy(new Proxy(target, { get: Reflect.get }), { })]),
    "a forwarding trap": make("(class { })", proxied({ preventExtensions: Reflect.preventExtensions })),
    "a trap that is undefined": make("(class { })", proxied({ defineProperty: undefined })),
    "an instance as the handler": make("(class { })", proxied(new class { preventExtensions(target) { return Reflect.preventExtensions(target); } })),
    "a restricted handler": make("(class { })", target => [target, new Proxy(target, Thread.restrict({ }))]),
    "a Proxy of an ordinary object": make("({ })", proxied({ })),
    "a Proxy of an array": make("[]", proxied({ })),
    "a Map": make("new Map"),
    "a RegExp": make("/a/g"),
    "a Proxy of a RegExp": make("/a/g", proxied({ })),
    "the global object": realm => [realm, realm],
    "a Proxy of the global object": realm => [realm, new Proxy(realm, { })],
};
const changes = {
    delete: {
        run: (target, key) => Reflect.deleteProperty(target, key),
        expected: undefined,
    },
    accessor: {
        run: (target, key) => Reflect.defineProperty(target, key, { get: () => "new" }),
        expected: "new",
    },
    set: {
        run: (target, key) => Reflect.set({ }, key, "new", target),
        expected: "new",
    },
};
for (const [name, makeBoth] of Object.entries(makers)) {
    for (const hasHeir of [false, true]) {
        for (const [change, { run, expected }] of Object.entries(changes)) {
            for (let round = 0; round < 4; round++) {
                const action = round & 1 ? "seal" : "freeze";
                const realm = createGlobalObject();
                const [target, object] = makeBoth(realm);
                const isGlobal = target === realm;
                if (isGlobal)
                    realm.loadString("var variable = 'old';");
                target[0] = "old";
                for (let i = 0; i < 100; i++)
                    target[`p${i}`] = "old";
                if (hasHeir)
                    realm.Object.create(target);
                const keys = [0, "p0", "p50", "p99", ...isGlobal ? ["variable"] : []];
                const shared = { isRunning: 0 };
                const thread = new Thread(() => {
                    Atomics.store(shared, "isRunning", 1);
                    while (Object.isExtensible(target)) { }
                    return keys.map(key => run(target, key));
                });
                while (!Atomics.load(shared, "isRunning")) { }
                Object[action](object);
                const results = thread.join();
                const what = `${action} ${name}${hasHeir ? " with an heir" : ""}, ${change}`;
                keys.forEach((key, i) => shouldBe(`${what}, ${key}: ${target[key]}`, `${what}, ${key}: ${results[i] ? expected : "old"}`));
                assert(action === "freeze" ? Object.isFrozen(target) : Object.isSealed(target), what);
            }
        }
    }
}

// A trap sees the steps of the specification.
{
    const steps = [];
    const handler = {
        getOwnPropertyDescriptor: (target, key) => (steps.push(`get ${String(key)}`), Reflect.getOwnPropertyDescriptor(target, key)),
        defineProperty: (target, key, descriptor) => (steps.push(`define ${String(key)} ${JSON.stringify(descriptor)}`), Reflect.defineProperty(target, key, descriptor)),
    };
    const target = { a: 1, get b() { return 2; } };
    Object.freeze(new Proxy(target, handler));
    shouldBe(steps.join("; "), `get a; define a {"writable":false,"configurable":false}; get b; define b {"configurable":false}`);
    steps.length = 0;
    Object.seal(new Proxy({ a: 1 }, handler));
    shouldBe(steps.join("; "), `define a {"configurable":false}`);
}

// What cannot be frozen still throws.
shouldThrow(() => Object.freeze(new Uint8Array(1)), TypeError);
shouldThrow(() => Object.freeze(new Proxy(new Uint8Array(1), { })), TypeError);
