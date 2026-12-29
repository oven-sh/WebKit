//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--forcePolyProto=1", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");
load("./resources/inline-caches.js", "caller relative");

// The instances of all these classes have one structure, and each prototype has its own.
function makeClass(above = { inherited: 2 }) {
    function Class() { }
    Class.prototype = { __proto__: above, x: 1, get self() { return this; } };
    return Class;
}
const prototypeOf = Object.getPrototypeOf;

new Thread(() => {
    for (const copies of [0, 3, 20]) {
        function checkCopy(expression, key, before, change, after, above) {
            const [base, ...crowd] = Array.from({ length: copies + 1 }, () => makeClass(above?.())).map(Class => () => new Class);
            check(expression, { base, key, crowd: copies ? crowd : undefined, before, change, after });
        }
        for (const read of ["o.x", "o[k]"]) {
            checkCopy(read, "x", 1, o => prototypeOf(o).x = 3, 3);
            checkCopy(read, "x", 1, o => Object.setPrototypeOf(o, { x: 3 }), 3);
        }
        checkCopy("o.x", "x", 1, o => Object.setPrototypeOf(o, null), undefined);
        checkCopy("o.x", "x", 1, o => Thread.restrict(prototypeOf(o)), "ConcurrentAccessError");
        checkCopy("o.self === o", "self", true, o => delete prototypeOf(o).self, false);
        checkCopy("o.inherited", "inherited", 2, o => prototypeOf(o).inherited = 3, 3);
        checkCopy("o.y", "y", undefined, o => prototypeOf(prototypeOf(o)).y = 3, 3);
        checkCopy(`"y" in o`, "y", false, o => prototypeOf(prototypeOf(o)).y = 3, true);
        checkCopy("k in o", "x", true, o => Object.setPrototypeOf(o, { }), false);
        checkCopy("o.inherited", "inherited", 2, o => Object.setPrototypeOf(prototypeOf(prototypeOf(o)), { inherited: 3 }), 3, () => new (makeClass()));

        for (const store of ["(o.y = 5, o.y)", "(o[k] = 5, o.y)"]) {
            checkCopy(store, "y", 5, o => define(prototypeOf(o), "y", { value: 3 }), 3);
            checkCopy(store, "y", 5, o => define(prototypeOf(prototypeOf(o)), "y", { set() { } }), undefined);
            checkCopy(store, "y", 5, o => Object.setPrototypeOf(o, define({ }, "y", { value: 3 })), 3);
        }
    }

    // A typed array hides what its prototypes have under a numeric name, and a private field is not inherited.
    {
        class Stamp extends function (o) { return o; } { #field; static has = o => #field in o; }
        const heir = new (makeClass({ NaN: 7 })), prototype = new Stamp(prototypeOf(heir)), array = Object.setPrototypeOf(new Uint8Array(1), heir);
        const read = o => o.NaN, crowd = Array.from({ length: 20 }, (_, i) => [{ ["p" + i]: 0, NaN: 1 }, 1]);
        [read, Stamp.has].forEach(f => noInline(f));
        for (let round = 0; round < 5; ++round) {
            for (const [o, expected] of [...crowd, [array, undefined], [prototype, 7], [heir, 7]]) {
                for (let i = 0; i < 30; ++i) {
                    shouldBe(read(o), expected);
                    shouldBe(Stamp.has(o), o === prototype);
                }
            }
        }
    }

    // The entry that lets a store pass a prototype is not one for a store to it.
    const store = (o, value) => { o.x = value; }, classes = Array.from({ length: 20 }, () => makeClass());
    noInline(store);
    for (let i = 0; i < testLoopCount; ++i) {
        const Class = classes[i % classes.length], o = new Class;
        store(o, "own");
        store(Class.prototype, i);
        shouldBe(`${o.x} ${Class.prototype.x}`, `own ${i}`);
    }
    const [base, ...crowd] = classes.map(Class => () => ({ heir: new Class, above: Class.prototype }));
    check("(o.heir.x = 1, o.above.x = 2)", { base, crowd, before: 2 });
}).join();

// A new prototype clears the allocation profile, one word after the other.
const Class = makeClass(), prototypes = [{ x: 1 }, { x: 1 }], gate = { isDone: false };
const construct = Class => new Class;
[Class, construct].forEach(f => noInline(f));
inParallel(2, index => {
    for (let i = 0; index && !Atomics.load(gate, "isDone"); ++i)
        Class.prototype = prototypes[i & 1];
    try {
        for (let i = 0; !index && i < 10 * testLoopCount; ++i)
            shouldBe(construct(Class).x, 1);
    } finally {
        Atomics.store(gate, "isDone", true);
    }
});
