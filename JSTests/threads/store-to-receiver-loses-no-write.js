//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/freezing.js", "caller relative");

// A store to a receiver finds a writable element, and then defines only its value. No change of another thread gets in between.
const heir = { store(value) { "use strict"; super[0] = value; } };
const stores = {
    "Reflect.set()": target => Reflect.set({ }, 0, "stored", target),
    "a Proxy": target => Reflect.set(new Proxy(target, { }), 0, "stored"),
    "super"(target) {
        try {
            heir.store.call(target, "stored");
            return true;
        } catch (error) {
            assert(error instanceof TypeError, error);
            return false;
        }
    },
};

function describeElement(target) {
    const { writable, configurable } = Object.getOwnPropertyDescriptor(target, 0) ?? { };
    return stateOf(target, 0) + (writable === false ? ", read-only" : "") + (configurable === false ? ", permanent" : "");
}

// Each gives the store's result, the change's result and the element's state, if the store is first and if it is second.
const races = {
    "delete": [target => delete target[0], "true true absent", "true true value stored"],
    "pop()": [target => Array.prototype.pop.call(target), "true stored absent", "true old value stored"],
    "accessor": [target => changes.accessor.run(target, 0), "true true accessor new", "false true accessor new"],
    "read-only": [target => Reflect.defineProperty(target, 0, { value: "new", writable: false }), "true true value new, read-only", "false true value new, read-only"],
};

// The first read-only element or accessor of a prototype stops the other threads.
function prototypeOf(source) {
    const realm = createGlobalObject();
    const target = realm.loadString(source);
    target[0] = "old";
    if (!source.includes("mapped"))
        Object.defineProperty(target, 0, { enumerable: false, writable: true });
    realm.Object.create(target);
    return target;
}

function race(target, store, name) {
    const [change, ...outcomes] = races[name];
    let storer, changer, result;
    withStopsHeldUp(1000, () => {
        // A definition needs that stop, so its thread has to be the first to ask for it.
        if (name === "accessor" || name === "read-only") {
            changer = started(() => change(target));
            pause(2);
        }
        storer = started(() => store(target));
        // If the store waits for the stop before it is made, the change comes in the middle.
        for (let waits = 0; waits < 100 && target[0] !== "stored"; waits++)
            pause(1);
        if (!changer)
            result = change(target);
    });
    const outcome = `${storer.join()} ${changer ? changer.join() : result} ${describeElement(target)}`;
    assert(outcomes.includes(outcome), outcome);
    return outcome === outcomes[0];
}

for (const source of ["({ })", "[]", "(class { })", "(function () { return arguments; })(1)", "(function (mapped) { return arguments; })(1)", "globalThis"]) {
    for (const name in races) {
        if (name === "pop()" && source !== "[]")
            continue;
        testCase(`${source} as a prototype: ${name}`, () => {
            for (const store of Object.values(stores))
                untilAccepted(1, 10, () => race(prototypeOf(source), store, name));
        });
    }
}

// Such an element of a global object needs the lock of the global proxy too, and backs off from who takes the two in the other order.
testCase("a global object that is no prototype", () => {
    const realm = Object.assign(createGlobalObject(), { 0: "old", other: 0 });
    const state = { isOver: false };
    const storeOther = () => Reflect.set({ }, "other", 1, realm);
    const threads = [() => stores["a Proxy"](realm), storeOther].map(func => started(() => {
        while (!Atomics.load(state, "isOver"))
            func();
    }));
    try {
        let deletions = 0;
        for (const end = preciseTime() + 1; deletions < 2 || (deletions < 20000 && preciseTime() < end);) {
            storeOther();
            deletions += 0 in realm;
            assert(delete realm[0], "the element has come back as permanent");
        }
    } finally {
        Atomics.store(state, "isOver", true);
        threads.forEach(thread => thread.join());
    }
});

testCase("a store leaves an object as a definition of the value does", () => {
    for (const make of [() => prototypeOf("({ })"), () => prototypeOf("(function (mapped) { return arguments; })(1)"), () => Object.assign(createGlobalObject(), { 0: "old" })]) {
        const [stored, defined] = [stores["Reflect.set()"], target => Reflect.defineProperty(target, 0, { value: "stored" })].map(func => {
            const target = make();
            const transitions = $vm.getStructureTransitionList(target).length;
            assert(func(target));
            return `${$vm.isHavingABadTime(target)} ${$vm.indexingMode(target)} ${$vm.getStructureTransitionList(target).length > transitions}`;
        });
        shouldBe(stored, defined);
    }
});

testCase("the thread's own trap has the results of the specification", () => {
    for (const [name, expected] of Object.entries({ "delete": "value stored, read-only, permanent", "accessor": "value stored, read-only", "read-only": "value stored, read-only" })) {
        const [target, heirOfTarget] = createGlobalObject().loadString(`const target = { 0: "old" }; [target, Object.create(target)]`);
        shouldBe(Reflect.set(new Proxy(target, { get defineProperty() { races[name][0](target); } }), 0, "stored"), true);
        shouldBe(describeElement(target), expected);
        heirOfTarget[0] = "own";
        shouldBe(Object.hasOwn(heirOfTarget, 0), false);
    }
});

shouldBe(failedCases, 0);
