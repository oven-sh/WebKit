//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/meetings.js", "caller relative");

// A store goes to the array as it is, with or without a hold. "Holds" in docs/ThreadsJIT.md.

const stores = {
    once(a, box, v) {
        a[0] = a[2] === v ? a[1] : v;
        a[2] = v;
    },
    inLoop(a, box, v) {
        for (let i = 0; i < box.end; i += 2)
            a[i] = v;
    },
    inLoopByField(a, box, v) {
        for (let i = 0; i < box.end; i += 2) {
            if (box.array[1] !== v)
                box.array[i] = v;
        }
    },
};

const hasBoth = (result, a, box, v) => a[0] === v && a[2] === v;
const changes = {
    grows: [a => a.push(...new Array(100).fill(a[1])), hasBoth],
    "becomes one of doubles": [a => a[1] = 0.5, hasBoth],
    "becomes one of values": [a => a[1] = "text", hasBoth],
    "becomes sparse": [a => a[1e7] = 1, hasBoth],
    "is frozen": [(a, box) => box.seen = String(Object.freeze(a)), (result, a, box, v) => String(a) === box.seen && result instanceof TypeError === (a[2] !== v)],
    shrinks: [(a, box) => box.seen = a.pop(), (result, a, box, v) => box.seen === v ? a.length === 2 : a[2] === v],
};

let count = 0;
for (const [old, value] of [[1, 2], [1.5, 2.5], ["a", "b"]]) {
    for (const store of Object.values(stores)) {
        for (const [name, [change, check]] of Object.entries(changes)) {
            atEachNode(`${store.name} with ${value}, in an array that ${name}`, {
                make() {
                    const array = JSON.parse(JSON.stringify([old, old, old]));
                    return [array, { array, end: 3, seen: null }, value];
                },
                use: String(store).replace("{", `{ /* ${++count} */`),
                change,
                check,
            });
        }
    }
}

atEachNode("a length behind a store", {
    make: () => [Array.of(1, 2), Int32Array.of(1)],
    use(a, box) {
        const length = a.length;
        const index = box[0];
        a[index] = length;
        return a.length > index;
    },
    change: (a, box) => box[0] = a.push(3) - 1,
    check: result => result === true,
});

// For what cannot be trained with the values that it gets. `prepare` gives the optimized call, the change and the result that is expected.
function atEachNodeOf(name, prepare) {
    for (let place = 1, hasMet = true; hasMet; ++place) {
        const [call, change, expected] = prepare();
        const changer = new Thread(() => {
            while (!Atomics.load(wordsOfMeeting, request)) { }
            change();
            Atomics.store(wordsOfMeeting, request, 0);
        });
        wordsOfMeeting[countdown] = place;
        const result = call();
        hasMet = !Atomics.exchange(wordsOfMeeting, countdown, 0);
        if (!hasMet)
            Atomics.store(wordsOfMeeting, request, 1);
        changer.join();
        assert(result === expected, `${name}: ${result} with the change at place ${place}`);
    }
}
noDFG(atEachNodeOf);

function compileIn(realm, parameters, body, train) {
    const probe = new Int32Array(1);
    const func = realm.Function("probe", "currentTier", `return function (${parameters}) { /* ${++count} */ probe[0] = currentTier(); ${body} };`)(probe, currentTier);
    noInline(func);
    let turn = 0;
    shouldReachTier(body, () => (train(func, turn++), probe[0]));
    return func;
}

const storeByAlias = compileIn(globalThis, "a, box", 'const b = box.b, first = a[0]; b[0] = "mine"; return a[0];', func => func(JSON.parse("[1, 1]"), { b: JSON.parse("[null]") }));
atEachNodeOf("a read behind a store of another shape", () => {
    const array = JSON.parse("[1, 1]");
    return [storeByAlias.bind(null, array, { b: array }), () => array[1] = "text", "mine"];
});

atEachNodeOf("a miss behind a change of the prototype", () => {
    const realm = createGlobalObject();
    const array = realm.JSON.parse('["x", "x", "x"]');
    const get = compileIn(realm, "a, i", "return a[i];", (func, turn) => func(array, turn % 5));
    return [get.bind(null, array, 2), () => (realm.Array.prototype[2] = "x", array.pop()), "x"];
});

for (const [body, value] of [["return a.includes(v);", 2], ["return a.includes(v);", "v"], ["return Object.hasOwn(a.slice(), 1);", 2]]) {
    atEachNodeOf(`${body} behind a change of the prototype`, () => {
        const realm = createGlobalObject();
        const array = realm.JSON.parse(JSON.stringify([1, value, 1]));
        const func = compileIn(realm, "a, v", body, func => func(array, value));
        return [func.bind(null, array, value), () => (realm.Array.prototype[1] = value, delete array[1]), true];
    });
}

atEachNodeOf("a search of a new array behind a change of the prototype", () => {
    const realm = createGlobalObject();
    const box = { value: 1 };
    const func = compileIn(realm, "box, n", "const a = new Array(3); a[0] = n; return a.includes(box.value);", func => func(box, 1));
    return [func.bind(null, box, 1), () => box.value = realm.Array.prototype[1] = 7, true];
});

class List extends Array { }
atEachNode("a loop over an instance of a subclass", {
    make: () => [List.of("a", "a", "a"), { end: 3 }, "b"],
    use: stores.inLoop,
    change: changes.grows[0],
    check: hasBoth,
});

// Whoever sees a flag sees what was stored before it, even into a new butterfly.
for (const flag of ["box.flag", "flags[0]"]) {
    atEachNode(`an element behind ${flag}`, {
        make: () => [JSON.parse("[1, 1]"), { flag: 1 }, JSON.parse("[1]")],
        use: `use(a, box, flags) { const first = flags[0] + a[1], flag = ${flag}; return a[0] >= flag && first > 0; }`,
        change(a, box, flags) {
            changes.grows[0](a);
            flags[0] = box.flag = a[0] = 2;
        },
        check: result => result === true,
    });
}
