//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/freezing.js", "caller relative");

// A store through a proxy looks at the target and its prototypes, and then defines on the target. No change of another thread gets in between.
const targets = {
    "an object": () => ({ }),
    "an array": () => [],
    "a function": () => function () { },
    "an Error": () => new Error,
    "arguments": () => (function () { return arguments; })(),
};
const proxies = {
    "a Proxy": target => new Proxy(target, { }),
    "two Proxies": target => new Proxy(new Proxy(target, { }), { }),
    "a set trap": target => new Proxy(target, { set: Reflect.set }),
    "a handler that is not cached": target => new Proxy(target, []),
};

// Calls step() over and over while another thread calls store(). Its argument waits until the store that is under way is over.
function whileStoring(store, step) {
    const state = { isOver: false, stores: 0 };
    const thread = started(() => {
        try {
            for (; !Atomics.load(state, "isOver"); Atomics.add(state, "stores", 1))
                store();
        } finally {
            Atomics.store(state, "isOver", true);
        }
    });
    const awaitStore = () => {
        for (const stores = Atomics.load(state, "stores"); stores === Atomics.load(state, "stores") && !Atomics.load(state, "isOver"););
    };
    try {
        for (let round = 0, end = preciseTime() + 0.03; round < 300 && (round < 3 || preciseTime() < end); round++) {
            step(() => {
                awaitStore();
                for (let i = round % 16; i--;)
                    Atomics.load(state, "isOver");
            });
        }
    } finally {
        Atomics.store(state, "isOver", true);
        thread.join();
    }
}

const writable = { value: 0, writable: true, configurable: true };
const setter = { set(value) { } };

function testDeletion(targetName, proxyName, key, inherited) {
    testCase(`${targetName} behind ${proxyName}: ${key} uncovers a ${inherited.set ? "setter" : "read-only property"}`, () => {
        const target = Object.setPrototypeOf(targets[targetName](), Object.defineProperty({ }, key, inherited));
        const proxy = proxies[proxyName](target);
        whileStoring(() => Reflect.set(proxy, key, 1), awaitStore => {
            Object.defineProperty(target, key, writable);
            awaitStore();
            assert(delete target[key]);
            awaitStore();
            assert(!Object.hasOwn(target, key), "the property has come back");
        });
    });
}

for (const key of ["name", 0]) {
    for (const targetName in targets)
        testDeletion(targetName, "a Proxy", key, setter);
    for (const proxyName in proxies)
        testDeletion("an object", proxyName, key, { value: 0 });

    testCase(`${key} becomes a setter`, () => {
        const target = { [key]: 0 };
        const proxy = new Proxy(target, { });
        whileStoring(() => assert(Reflect.set(proxy, key, 1), "the store was refused"), awaitStore => {
            for (const descriptor of [setter, writable]) {
                Object.defineProperty(target, key, descriptor);
                awaitStore();
            }
        });
    });
}

shouldBe(failedCases, 0);
