//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/meetings.js", "caller relative");

// "The heap" in docs/ThreadsJIT.md.

function objectWith(...names)
{
    const object = { };
    for (const name of names)
        object[name] = name;
    return object;
}
const six = ["a", "b", "c", "d", "e", "f"], ten = [...six, "g", "h", "i", "j"];
const twice = object => [object, object];
const isOneOf = (...allowed) => result => allowed.includes(String(result));

atEachNode("two tests have no intersection", {
    make: () => [objectWith("a"), objectWith("a")],
    others: [() => [objectWith("a", "z", "y"), null], () => [objectWith("a"), objectWith("a", "y")]],
    use(p, q) {
        const a = p.a;
        const o = q !== null && q.y !== undefined ? q : p;
        return a + o.y;
    },
    change(p) { p.y = "y"; },
    check: isOneOf("aundefined", "ay"),
});

var readY = o => o.y;
for (let i = 0; i < 2000; ++i)
    readY(i % 2 ? objectWith("a", "y") : objectWith("a", "z", "y"));
atEachNode("a test passes that an earlier one has ruled out", {
    make: () => [objectWith("a"), { isSet: false }],
    others: [() => [objectWith("a", "z", "y"), { isSet: true }]],
    use(p, flag) {
        const a = p.a;
        return flag.isSet ? a + readY(p) : a;
    },
    change(p, flag) { p.y = "y"; flag.isSet = true; },
    check: isOneOf("a", "ay"),
});

atEachNode("a switch on a proven structure has a default", {
    make: () => [objectWith("a", "x")],
    others: [() => [objectWith("a", "b", "x")], () => [objectWith("a", "b", "c", "x")]],
    use(p) { return p.a + p.x; },
    change(p) { p.q = "q"; p.r = "r"; },
    check: isOneOf("ax"),
});

for (const names of [["x"], [...six, "x"]]) {
    const make = () => twice(objectWith("first", ...names));
    const use = { use(p) { return p.first + p.x; } }.use;
    atEachNode("a slot is not given to another name", { make, use, change(p) { delete p.x; p.other = "other"; }, check: isOneOf("firstx", "firstundefined") });
    atEachNode("a slot is not given to an accessor", { make, use, change(p) { Object.defineProperty(p, "x", { get: () => "got" }); }, check: isOneOf("firstx", "firstgot") });
    atEachNode("a dictionary does not reuse an older slot", {
        make, use,
        change(p) { $vm.toUncacheableDictionary(p); delete p.x; p.other = "other"; },
        check: isOneOf("firstx", "firstundefined"),
    });
    atEachNode("no older value by an alias", {
        make,
        use(p, q) { return [p.x, q.x, p.x]; },
        change(p) { p.x = "y"; },
        check: isOneOf("x,x,x", "x,x,y", "x,y,y", "y,y,y"),
    });
    atEachNode("a store that repeats a value is made", {
        make,
        use(p, q) { p.x = 1; const seen = q.x; p.x = 1; return seen; },
        change(p) { p.x = 2; },
        check: (seen, p) => seen === 1 || p.x === 1,
    });
    atEachNode("a store to a deleted property", {
        make,
        use(p) { const old = p.x; if (old === undefined || old === "never") p.x = "new"; return old; },
        others: [() => { const [p] = make(); p.x = "never"; return [p]; }],
        change(p) { delete p.x; },
        check: (old, p) => p.x === (old === undefined ? "new" : undefined),
    });
    atEachNode("a store beside a change of kind", {
        make,
        use(p) { p.x = p.first; },
        change(p) { Object.defineProperty(p, "x", { get: () => "got", set() { } }); },
        check: (result, p) => p.x === "got",
    });
    atEachNode("a store beside growth", {
        make,
        use(p) { p.x = p.x + "1"; p.x = p.x + "2"; return p.x; },
        change(p) { for (let i = 0; i < 20; ++i) p["k" + i] = i; },
        check: (result, p) => result === "x12" && p.x === "x12" && p.k19 === 19,
    });
}

const inherited = { x: "inherited" };
atEachNode("a deletion uncovers what is inherited", {
    make: () => [Object.assign(Object.create(inherited), { first: "", x: "own" })],
    use(p) { return p.first + p.x; },
    change(p) { delete p.x; },
    check: isOneOf("own", "inherited"),
});

const getter = { get: () => "got", configurable: true };
for (const change of [p => delete p.x, p => Object.defineProperty(p, "x", { value: 0x1234 })]) {
    atEachNode("the slot of an accessor stays one", {
        make: () => [Object.defineProperty({ first: "" }, "x", getter)],
        use(p) { return p.first + p.x; },
        change,
        check: isOneOf("got", "undefined", "4660"),
    });
}

atEachNode("no absence after a presence", {
    make: () => twice(objectWith("a")),
    others: [() => [objectWith("a"), objectWith("a", "late")]],
    use(p, q) { return [p.a, q.late, p.late]; },
    change(p) { p.late = "late"; },
    check: isOneOf("a,,", "a,,late", "a,late,late"),
});

for (const names of [["a"], six, [...six, "g"], ten]) {
    const last = names.at(-1);
    for (const others of [[], [() => [objectWith("a", "z", ...names)], () => [objectWith("z", "a", ...names.slice(2))]]]) {
        const use = { use(p) { const a = p.a; p.mine = a; p.mineToo = a; } }.use;
        const make = () => [objectWith(...names)];
        atEachNode("two additions", { make, others, use, change(p) { p.theirs = 2; }, check: (result, p) => p.mine === "a" && p.mineToo === "a" && p.theirs === 2 && p[last] === last });
        atEachNode("an addition beside a store", { make, others, use, change(p) { p[last] = "a"; }, check: (result, p) => p.mine === "a" && p[last] === "a" });
    }
}

atEachNode("an object is new until it is published", {
    make: () => [{ object: null, sawIt: false }],
    use(box) { const object = { a: 1 }; box.object = object; object.b = 2; object.c = 3; },
    change(box) { if (box.sawIt = !!box.object) box.object.theirs = 4; },
    check: (result, { object, sawIt }) => object.b === 2 && object.c === 3 && object.theirs === (sawIt ? 4 : undefined),
});

atEachNode("a named property of an array that is shifted", {
    make: () => [Object.assign(new Array(1500).fill(7), { first: "", x: "x" })],
    use(p) { return p.first + p.x; },
    change(p) { p.shift(); p.shift(); },
    check: isOneOf("x"),
});

const getSeven = () => 7;
const toGetter = object => Object.defineProperty(object, "x", { get: getSeven, configurable: true });
var readTwo;
atEachNode("a value is not taken for an accessor", {
    prepare(place) {
        readTwo = new Function("p", "q", "skips", `if (!skips) return [p.x, q.x]; // ${place}`);
        for (let i = 0; i < 300; ++i)
            readTwo({ x: 0x1234 }, toGetter({ x: 0 }), false);
    },
    make: meets => [{ x: 0x1234 }, !meets],
    use(p, skips) { return readTwo(p, p, skips); },
    change: toGetter,
    check: isOneOf("4660,4660", "4660,7", "7,7"),
});

atEachNode("a read behind 'in'", {
    make: () => [objectWith("a")],
    others: [() => [objectWith("a", "x")]],
    use(p) { return [p.x, "x" in p, p.x]; },
    change(p) { p.x = "x"; },
    check: isOneOf(",false,", ",false,x", ",true,x", "x,true,x"),
});

for (const asks of ["Object.hasOwn(p, 'late')", "Object.keys(p).length > 1", "'late' in p", "p.late === 'late'"]) {
    atEachNode(`${asks} behind a read by an alias`, {
        make: () => twice(objectWith("a")),
        others: [() => [objectWith("a"), objectWith("a", "late")]],
        use: `use(p, q) { return [p.a, q.late, ${asks}]; }`,
        change(p) { p.late = "late"; },
        check: isOneOf("a,,false", "a,,true", "a,late,true"),
    });
}

for (const names of [["a", "x"], [...ten, "x"]]) {
    atEachNode("what the owner of a restricted object stores", {
        make: () => [objectWith(...names), preciseTime()],
        use(p) { return [p.a, p.x]; },
        change(p) { Thread.restrict(p); p.x = "secret"; },
        // meet() in DFGSharedHeap.cpp can give up after a millisecond. Then a read in the runtime can be under way during restrict(), and may finish later.
        check: (result, p, start) => result instanceof Error || String(result) === "a,x" || (String(result) === "a,secret" && preciseTime() - start >= 0.001),
    });
}

atEachNode("a store behind a flag", {
    make: () => [objectWith("a", "stored"), { isOn: false }],
    use(p, flag) { const a = p.a, isOn = flag.isOn; p.stored = "mine"; return a && isOn; },
    change(p, flag) { delete p.stored; p.stored = "new"; flag.isOn = true; },
    check: (isOn, p) => !isOn || p.stored === "mine",
});

const withInherited = { inherited: "old" };
atEachNode("a property that shadows, behind a flag", {
    make: () => [Object.assign(Object.create(withInherited), { a: 1 }), { isOn: false }],
    use(p, flag) { return [p.a, flag.isOn, p.inherited]; },
    change(p, flag) { p.inherited = "new"; flag.isOn = true; },
    check: isOneOf("1,false,old", "1,false,new", "1,true,new"),
});

atEachNode("the length of a new butterfly, behind a flag", {
    make: () => [Array.of(1), { isOn: false }],
    use(list, flag) { return [list.length, flag.isOn, list.length]; },
    change(list, flag) { list.push(...new Array(99).fill(1)); flag.isOn = true; },
    check: ([, isOn, length]) => !isOn || length === 100,
});

function withoutPrototype(...names)
{
    const object = Object.create(null);
    for (const name of names)
        object[name] = name;
    return object;
}
var storeByKey;
for (const [first, change] of [[["a"], p => { p.y = "theirs"; }], [six.slice(0, 5), Object.preventExtensions]]) {
    atEachNode("a store whose key turns out to be constant", {
        prepare(place) {
            storeByKey = new Function("object", "key", "value", `object[key] = value; // ${first} ${place}`);
            for (let i = 0; i < 300; ++i)
                storeByKey(withoutPrototype("a"), i & 1 ? "k" : "l", i);
        },
        make: () => [withoutPrototype(...first, "m")],
        others: [() => [withoutPrototype(...first, "n")]],
        use(p) { const a = p.a; storeByKey(p, "x", "mine"); return [a, p.x]; },
        change,
        check: ([, x], p) => x === p.x,
    });
}

atEachNode("a read behind a store by an alias", {
    prepare() { },
    make: () => twice(objectWith("a", "x")),
    others: [() => { const q = objectWith("a", "x"); delete q.x; return [objectWith("a", "x"), q]; }],
    use(p, q) { const a = p.a; q.x = "mine"; return [a, p.x]; },
    change(p) { delete p.x; },
    check: isOneOf("a,mine", "a,"),
});

var constantHolder, readConstant;
atEachNode("a folded property of an object that has had a transition", {
    prepare(place) {
        const names = [...ten, "unique" + place, "x"];
        objectWith(...names, "more");
        constantHolder = objectWith(...names);
        // The parser knows no constant behind a branch.
        readConstant = new Function("holder", `return flag => { const p = holder; return flag.skips ? [] : [p.a, flag.isOn, p.x]; }; // ${place}`)(constantHolder);
    },
    make: () => [{ isOn: false, skips: false }],
    use(flag) { return readConstant(flag); },
    change(flag) { constantHolder.more = 1; constantHolder.x = "new"; flag.isOn = true; },
    check: ([, isOn, x]) => !isOn || x === "new",
});

atEachNode("the lastIndex of a restricted RegExp", {
    prepare() { },
    make: () => [/a/g],
    use(regExp) { return regExp.lastIndex; },
    change(regExp) { Thread.restrict(regExp); regExp.lastIndex = 77; },
    check: result => result !== 77,
});

// x is some array or a Map without elements. The later test admits a Map with integers, which the older fact must not rule out.
const seenMatches = new WeakSet, tagged = o => Object.assign(o, { tag: 1 });
var storeQuarter;
atEachNode("a store to what was either an array or a tested Map", {
    prepare(place) {
        let tagOf;
        [tagOf, storeQuarter] = new Function(`const tagOf = o => o.tag; return [tagOf, (o, isWanted) => { if (isWanted && tagOf(o)) o[0] = 0.25; }]; // ${place}`)();
        for (let i = 0; i < 300; ++i) {
            tagOf(Object.assign(tagged(new Map), [1]));
            storeQuarter(tagged([0.5]), true);
        }
    },
    make: isForMeeting => [tagged(new Map), "", !!isForMeeting],
    others: [() => [tagged(new Map), "ab", false]],
    use(item, text, isWanted) {
        let x, n;
        if (text) {
            x = text.match(/[a-z]/g);
            n = seenMatches.has(x) ? 1 : 0;
        } else {
            x = item;
            n = x.tag;
        }
        storeQuarter(x, isWanted);
        return n;
    },
    change(item) { item[0] = 1; },
    check: (_, item) => item[0] === 1 || item[0] === 0.25,
});
