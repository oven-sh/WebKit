//@ slow!
//@ requireOptions("--useJSThreads=1", "--useJSThreadInlineJoin=0", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

function forIn(object) {
    const keys = [];
    for (const key in object)
        keys.push(key);
    return keys;
}
function functionWithOnlyPrototypeLazy() {
    const func = function () { };
    Object.keys(func);
    return func;
}
function dictionaryWithChild() {
    const func = functionWithOnlyPrototypeLazy();
    func.child = Object.create(func);
    return $vm.toUncacheableDictionary(func);
}
function strictArguments() {
    "use strict";
    return arguments;
}
const newReflect = () => createGlobalObject().Reflect;

// The first listing creates the lazy properties of these objects. It still gives the keys of one moment.
const cases = [
    [() => function () { }, Object.keys],
    [() => () => { }, Object.getOwnPropertyNames],
    [() => new Error, Object.getOwnPropertyNames],
    [strictArguments, Object.getOwnPropertyNames],
    [() => function () { }, forIn, { skipsDeletedKeys: true }],
    [strictArguments, object => forIn(new Proxy(object, { })), { skipsDeletedKeys: true }],
    [functionWithOnlyPrototypeLazy, object => Object.entries(object).map(([key]) => key)],
    // The read flattens the dictionary, which keeps its structure.
    [dictionaryWithChild, Reflect.ownKeys, { deletesName: true, lastly: "object.child.prototype" }],
    // These read the properties of a static table.
    [newReflect, object => Object.keys(Object.getOwnPropertyDescriptors(object))],
    [newReflect, object => Object.keys(new Proxy(object, { }))],
    [newReflect, object => Object.keys({ ...new Proxy(object, { }) })],
    [newReflect, object => Object.keys({ first: 1, ...new Proxy(object, { }) })],
    [newReflect, object => Object.keys(Object.assign({ }, new Proxy(object, { })))],
    [newReflect, object => Object.entries(new Proxy(object, { })).map(([key]) => key)],
    [newReflect, object => Object.values(new Proxy(object, { })).map(value => ({ 13: "0", 2: "y", 1: "x" })[value])],
];

for (const [make, list, { skipsDeletedKeys, deletesName, lastly = "" } = { }] of cases) {
    const box = { object: null }, turns = new Int32Array(128);
    const begun = 0, done = 32, isShared = 64, delay = 96;
    const change = new Function("object", `${deletesName ? "delete object.name" : "object[0] = 13"}; object.y = 2; delete object.x; ${lastly} // ${Math.random()}`);
    const changer = new Thread(() => {
        try {
            for (let turn = 1, seen; (seen = Atomics.load(turns, begun)) >= 0;) {
                if (seen < turn)
                    continue;
                // A reader only lets go of a lock that has the shared bit, which it gets from many reads.
                for (let i = turn % 2 * 400; i--;)
                    Object.isFrozen(box.object);
                Atomics.store(turns, isShared, turn);
                for (let i = turn % 101; i--;)
                    Atomics.add(turns, delay, 1);
                change(box.object);
                Atomics.store(turns, done, turn++);
            }
        } finally {
            Atomics.store(turns, isShared, 0x7fffffff);
            Atomics.store(turns, done, 0x7fffffff);
        }
    });
    try {
        for (let turn = 1, end = preciseTime() + 0.1; turn < 100 || preciseTime() < end; ++turn) {
            const object = box.object = make();
            object.x = 1;
            Atomics.store(turns, begun, turn);
            while (Atomics.load(turns, isShared) < turn) { }
            const keys = list(object);
            if ((keys.includes("y") || (!skipsDeletedKeys && !keys.includes("x"))) && (deletesName ? keys.includes("name") : !keys.includes("0")))
                throw new Error(`the keys of ${make} by ${list} have a later change without the first`);
            while (Atomics.load(turns, done) < turn) { }
        }
    } finally {
        Atomics.store(turns, begun, -1);
        changer.join();
    }
}
