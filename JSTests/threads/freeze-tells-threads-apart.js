//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0")
load("./resources/freezing.js", "caller relative");

// Object.freeze() only allows for another Thread's deletion or redefinition of the same key. What its own traps do or say has the results of the specification.
const elsewhere = func => new Thread(func).join();

// The function runs once, when the trap has its answer for the key. It can replace that.
function freeze(target, key, meanwhile, moreTraps) {
    Object.freeze(new Proxy(target, {
        getOwnPropertyDescriptor(target, name) {
            const descriptor = Reflect.getOwnPropertyDescriptor(target, name);
            return (name === key && meanwhile()) || descriptor;
        },
        ...moreTraps,
    }));
}

const distractions = {
    "nothing": () => { },
    "a collection": () => elsewhere(fullGC),
    "a reader": (target, key) => elsewhere(() => Object.getOwnPropertyDescriptor(target, key)),
    "a reader that locks exclusively": target => elsewhere(() => Atomics.wait(target, "other", -1, 0)),
    "another's store": (target, key) => elsewhere(() => Reflect.set({ }, key, "stored", target)),
    "another's definition of only the value": (target, key) => elsewhere(() => Reflect.defineProperty(target, key, { value: "defined" })),
    "another's deletion of another key": target => elsewhere(() => delete target.other),
    "a store of its own": target => { target.other = 1; },
    "a refused freeze of the same object": target => shouldThrow(() => Object.freeze(new Proxy(target, { preventExtensions: () => false })), TypeError),
    "a race for another object": (_, key) => {
        const other = { [key]: 1 };
        freeze(other, key, () => { elsewhere(() => delete other[key]); });
    },
};

function testAll(where) {
    for (const [name, distract] of Object.entries(distractions)) {
        for (const key of ["0", "named"]) {
            const outcome = (by, change) => {
                const target = { [key]: "old", other: 0 };
                try {
                    freeze(target, key, () => {
                        distract(target, key);
                        by(() => changes[change].run(target, key));
                    });
                } catch (error) {
                    return error.name;
                }
                return stateOf(target, key);
            };
            testCase(`${where}: its own change of ${key}, after ${name}`, () => {
                shouldBe(outcome(func => func(), "accessor"), "value undefined");
                shouldBe(outcome(func => func(), "delete"), "TypeError");
            });
            testCase(`${where}: another's change of ${key}, after ${name}`, () => {
                shouldBe(outcome(elsewhere, "accessor"), "accessor new");
                shouldBe(outcome(elsewhere, "delete"), "absent");
            });
        }
    }
}
testAll("the main thread");
elsewhere(() => testAll("Threads of one VM"));

testCase("a trap that calls an accessor a value is believed", () => {
    const target = { get key() { return "old"; } };
    freeze(target, "key", () => ({ value: 1, configurable: true }));
    shouldBe(stateOf(target, "key"), "value undefined");
});

testCase("a defineProperty trap gets the descriptor of the specification", () => {
    const target = { key: "old" };
    freeze(target, "key", () => { elsewhere(() => changes.accessor.run(target, "key")); }, { defineProperty: Reflect.defineProperty });
    shouldBe(stateOf(target, "key"), "value undefined");
});

testCase("the invariants of a Proxy hold for JavaScript in the middle of a race", () => {
    const target = { key: "old" };
    const liar = new Proxy(target, { ownKeys: () => ["key"], getOwnPropertyDescriptor: () => ({ configurable: true }) });
    freeze(target, "key", () => {
        elsewhere(() => delete target.key);
        shouldThrow(() => Reflect.ownKeys(liar), TypeError);
        shouldThrow(() => Reflect.getOwnPropertyDescriptor(liar, "key"), TypeError);
    });
});

testCase("a race is no excuse for an answer that promised not to change", () => {
    const target = { get key() { } };
    shouldThrow(() => freeze(target, "key", () => (elsewhere(() => Object.freeze(target)), { value: 1 })), TypeError);
});

const readers = {
    "a hot loop": new Function("target", "for (let i = 0; i < 100000; i++) globalThis.sink = target[0] ?? target.missing;"),
    "all descriptors": Object.getOwnPropertyDescriptors,
    "a lazy property": target => target.WeakRef ?? target.stack ?? target.prototype,
    "an heir": Object.create,
    "a deletion that finds nothing": target => delete target.ghost && delete target[7],
};
for (const [name, read] of Object.entries(readers)) {
    testCase(`${name} is no excuse for a key that never was`, () => {
        for (const ghost of ["ghost", "7"]) {
            for (const target of [{ }, [1], new Map, new Error, function () { }, createGlobalObject()]) {
                const ownKeys = () => (elsewhere(() => void read(target)), [...Reflect.ownKeys(target), ghost]);
                shouldThrow(() => Object.freeze(new Proxy(target, { ownKeys })), TypeError);
            }
        }
    });
}

const permanentValues = () => [[[], "length"], [/a/, "lastIndex"], [createGlobalObject().loadString("var variable; globalThis"), "variable"], [{ key: 1 }, "key"]];
for (const [name, meanwhile] of Object.entries({
    "a reader": (target, key) => Atomics.wait(target, key, -1, 0),
    "a deletion": target => delete target.other,
    "a definition": (target, key) => Object.defineProperty(target, key, { configurable: false }),
    "seal()": Object.seal,
})) {
    testCase(`two wrong answers and ${name} leave no permanent value writable`, () => {
        for (const pretends of [false, true]) {
            for (const [target, key] of permanentValues()) {
                target.other = 1;
                const getOwnPropertyDescriptor = (behind, name) => {
                    if (name !== key)
                        return Reflect.getOwnPropertyDescriptor(behind, name);
                    elsewhere(() => void meanwhile(target, key));
                    return { get() { }, configurable: true };
                };
                const defineProperty = pretends ? (behind, name, descriptor) => name === key || Reflect.defineProperty(behind, name, descriptor) : undefined;
                const isPermanent = key !== "key" || name === "a definition" || name === "seal()";
                try {
                    Object.freeze(new Proxy(new Proxy(target, { getOwnPropertyDescriptor }), { getOwnPropertyDescriptor, defineProperty }));
                } catch (error) {
                    assert(error instanceof TypeError, error);
                    continue;
                }
                if (isPermanent)
                    shouldHaveLevel("freeze", target);
            }
        }
    });
}

testCase("a race is no excuse for a wrong answer after a defineProperty trap", () => {
    for (const key of ["0", "named"]) {
        const target = { get [key]() { } };
        const getOwnPropertyDescriptor = () => (elsewhere(() => changes.value.run(target, key)), { get() { }, configurable: true });
        shouldThrow(() => Object.freeze(new Proxy(new Proxy(target, { getOwnPropertyDescriptor }), { defineProperty: Reflect.defineProperty })), TypeError);
    }
});

testCase("a race is no excuse for leaving out a key", () => {
    for (const [trap, answer] of [["ownKeys", []], ["getOwnPropertyDescriptor", undefined]]) {
        const target = [1];
        shouldThrow(() => Object.freeze(new Proxy(target, { [trap]: () => (elsewhere(() => changes.accessor.run(target, 0)), answer) })), TypeError);
    }
});

testCase("a refused definition is no excuse", () => {
    for (const [target, key] of permanentValues().slice(0, 3)) {
        shouldThrow(() => freeze(target, key, () => {
            shouldBe(elsewhere(() => Reflect.defineProperty(target, key, { writable: false, configurable: true })), false);
            Object.defineProperty(target, key, { writable: false });
        }), TypeError);
    }
});

testCase("a redefinition is no excuse for a key that is gone", () => {
    for (const key of ["0", "named"]) {
        const target = { [key]: "old" };
        shouldThrow(() => freeze(target, key, () => void (elsewhere(() => changes.accessor.run(target, key)), delete target[key])), TypeError);
    }
});

testCase("another thread makes a permanent value read-only", () => {
    for (const [target, key] of permanentValues()) {
        freeze(target, key, () => { elsewhere(() => Reflect.defineProperty(target, key, { value: 2 ** 31, writable: false, configurable: false })); });
        shouldHaveLevel("freeze", target);
    }
});

const Field = class extends function (target) { return target; } { key = "new"; };
const Element = class extends function (target) { return target; } { 0 = "new"; };
for (const [name, [make, key, change]] of Object.entries({
    "delete by name": [() => ({ key: 1 }), "key", target => delete target.key],
    "delete by index": [() => [1], "0", target => delete target[0]],
    "pop()": [() => [1], "0", target => target.pop()],
    "shift()": [() => [1], "0", target => target.shift()],
    "splice()": [() => [1], "0", target => target.splice(0, 1)],
    "a shorter length": [() => [1], "0", target => target.length = 0],
    "a field of a class": [() => ({ get key() { } }), "key", target => new Field(target)],
    "a field of a class on arguments": [function () { return Object.defineProperty(arguments, 0, { get() { }, configurable: true }); }, "0", target => new Element(target)],
    "seal()": [() => [1], "0", target => Object.seal(target)],
})) {
    testCase(`hot code of another thread: ${name}`, () => {
        noInline(change);
        const target = make();
        let state;
        freeze(target, key, () => {
            elsewhere(() => {
                for (let i = 0; i < 2000; i++)
                    change(Object.preventExtensions(make()));
                change(target);
            });
            state = stateOf(target, key);
        });
        shouldBe(stateOf(target, key), state);
        shouldHaveLevel("freeze", target);
    });
}

testCase("another thread redefines a value that is still in a static table", () => {
    const target = $vm.createStaticCustomValue();
    freeze(target, "testStaticValue", () => { elsewhere(() => changes.accessor.run(target, "testStaticValue")); });
    shouldBe(stateOf(target, "testStaticValue"), "accessor new");
});

testCase("another thread freezes an accessor", () => {
    for (const defineProperty of [undefined, Reflect.defineProperty]) {
        const target = { get key() { return "old"; } };
        freeze(target, "key", () => { elsewhere(() => Object.freeze(target)); }, { defineProperty });
        shouldBe(stateOf(target, "key"), "accessor old");
    }
});

testCase("another thread shortens an array and freezes it", () => {
    for (const key of ["0", "2"]) {
        const target = [1, 2, 3];
        freeze(target, key, () => {
            elsewhere(() => {
                target.length = 2;
                Object.freeze(target);
            });
        });
        shouldBe(target.join(), "1,2");
    }
    const target = [1];
    Object.seal(new Proxy(target, { get defineProperty() { elsewhere(() => Reflect.defineProperty(target, "length", { value: 0, writable: false })); } }));
    shouldBe(target.length, 0);
});

testCase("an argument that becomes read-only is not mapped any more", () => {
    (function (parameter) {
        const target = arguments;
        freeze(target, "0", () => (elsewhere(() => Reflect.defineProperty(target, 0, { enumerable: false })), { get() { }, configurable: true }));
        parameter = "new";
        shouldHaveLevel("freeze", target);
        shouldBe(target[0], "old");
    })("old");
});

testCase("Threads of one VM finish in any order", () => {
    const freezers = Array.from({ length: 100 }, (_, i) => {
        const target = { key: "old" };
        const [hasArrived, mayGoOn] = [new Latch, new Latch];
        const thread = new Thread(freeze, target, "key", () => {
            hasArrived.open();
            mayGoOn.wait();
            if (i & 1)
                changes.accessor.run(target, "key");
        });
        hasArrived.wait();
        if (!(i & 1))
            changes.accessor.run(target, "key");
        return { target, thread, mayGoOn };
    });
    for (let turn = 0; turn < freezers.length; turn++) {
        const i = turn * 37 % freezers.length;
        freezers[i].mayGoOn.open();
        freezers[i].thread.join();
        shouldBe(stateOf(freezers[i].target, "key"), i & 1 ? "value undefined" : "accessor new");
    }
});

testCase("a custom getter that lets another thread in every time is called once", () => {
    const target = $vm.createCustomGetterObject();
    let calls = 0;
    Object.defineProperty(target, "shouldThrow", { get: () => elsewhere(() => (target.calls = ++calls) > 5) });
    Object.defineProperty(target, "customGetter", { });
    shouldBe(calls, 1);
});

testCase("a custom getter that stores to its own property is called once", () => {
    const target = $vm.createCustomGetterObject();
    let calls = 0;
    Object.defineProperty(target, "shouldThrow", { get: () => void (target.customGetter = ++calls) });
    Object.defineProperty(target, "customGetter", { });
    shouldBe(calls, 1);
});

shouldBe(failedCases, 0);
