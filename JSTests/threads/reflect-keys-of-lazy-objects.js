//@ slow!
//@ requireOptions("--useJSThreads=1", "--useJSThreadInlineJoin=0")
load("./resources/harness.js", "caller relative");

function forIn(object) {
    const keys = [];
    for (const key in object)
        keys.push(key);
    return keys;
}
function strictArguments() {
    "use strict";
    return arguments;
}

// The first listing creates the lazy properties of these objects. It still gives the keys of one moment.
const cases = [
    [() => function () { }, Object.keys],
    [() => () => { }, Object.getOwnPropertyNames],
    [() => new Error, Object.getOwnPropertyNames],
    [strictArguments, Object.getOwnPropertyNames],
    [() => function () { }, forIn],
    [strictArguments, object => forIn(new Proxy(object, { }))],
];

for (const [make, list] of cases) {
    const box = { object: null }, turns = new Int32Array(128);
    const begun = 0, done = 32, delay = 96;
    const change = new Function("object", `object[0] = 13; object.y = 2; // ${Math.random()}`);
    const changer = new Thread(() => {
        try {
            for (let turn = 1, seen; (seen = Atomics.load(turns, begun)) >= 0;) {
                if (seen < turn)
                    continue;
                change(box.object);
                Atomics.store(turns, done, turn++);
            }
        } finally {
            Atomics.store(turns, done, 0x7fffffff);
        }
    });
    try {
        for (let turn = 1, end = preciseTime() + 0.1; turn < 100 || preciseTime() < end; ++turn) {
            const object = box.object = make();
            object.x = 1;
            Atomics.store(turns, begun, turn);
            for (let i = turn % 37; i--;)
                Atomics.add(turns, delay, 1);
            const keys = list(object);
            if (keys.includes("y") && !keys.includes("0"))
                throw new Error(`the keys of ${make} by ${list} have the second change without the first`);
            while (Atomics.load(turns, done) < turn) { }
        }
    } finally {
        Atomics.store(turns, begun, -1);
        changer.join();
    }
}
