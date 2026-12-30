//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/meetings.js", "caller relative");

// Whoever sees a flag also sees what was stored before it, even if the code has read that earlier or has folded it.
const isNew = result => result === "new";

atEachNode("what a flag announces", {
    make: () => [{ isReady: false }, { table: "old" }],
    others: [() => [{ isReady: true }, { table: "new" }]],
    use(flag, holder) { const early = holder.table; return flag.isReady ? holder.table : early === "" ? "" : "new"; },
    change(flag, holder) { holder.table = "new"; Atomics.store(flag, "isReady", true); },
    check: isNew,
});

for (const List of [Array, Int8Array]) {
    atEachNode("what a flag announces in a loop", {
        make: () => [List.of(0, 0), { table: "old" }],
        others: [() => [List.of(0, 1), { table: "new" }]],
        use(isLoaded, holder) {
            let table = "new";
            for (let i = 0; i < isLoaded.length; ++i) {
                if (isLoaded[i])
                    table = holder.table;
            }
            return table;
        },
        change(isLoaded, holder) { holder.table = "new"; isLoaded[1] = 1; },
        check: isNew,
    });
}

const raised = { isUp: true }, lowered = { isUp: false };
globalThis.raisedPrototype = raised;
const flags = [
    ["flag.isUp", () => ({ isUp: false }), flag => { flag.isUp = true; }],
    ["flag[0]", () => Array.of(0), flag => { flag[0] = 1; }],
    ["flag[1]", () => new Int32Array(2), flag => { flag[1] = 1; }],
    ["flag.length > 1", () => Array.of(0), flag => { flag.push(1); }],
    ["flag.get()", () => { let isUp = false; return { get: () => isUp, set() { isUp = true; } }; }, flag => flag.set()],
    ["flag[2]", () => (function () { return arguments; })(0, 0, 0), flag => { flag[2] = 1; }],
    ["flag.has(1)", () => new Set, flag => { flag.add(1); }],
    ["flag.size", () => new Map, flag => { flag.set(1, 1); }],
    ["'isUp' in flag", () => ({ other: 1 }), flag => { flag.isUp = true; }],
    ["flag.__proto__ === raisedPrototype", () => Object.create(lowered), flag => { Object.setPrototypeOf(flag, raised); }],
    ["flag.isUp === true", () => Object.create(lowered), flag => { Object.setPrototypeOf(flag, raised); }],
];
for (const [test, makeFlag, raise] of flags) {
    const raisedFlag = () => { const flag = makeFlag(); raise(flag); return flag; };
    atEachNode(`what ${test} announces`, {
        make: () => [makeFlag(), { table: "old" }, new Int8Array(1)],
        others: [() => [raisedFlag(), { table: "new" }, Int8Array.of(1)]],
        use: `use(flag, holder, bytes) {
            const early = folded === holder.table, byte = bytes[0];
            return ${test} ? [folded, holder.table, bytes[0], early, byte] : null;
        }`,
        change(flag, holder, bytes) { holder.table = "new"; bytes[0] = 1; raise(flag); },
        check: result => !result || result.slice(0, 3).join() === "new,new,1",
    });
}

atEachNode("a property that a flag announces", {
    make: () => [{ isReady: false }, { other: 1 }],
    others: [() => [{ isReady: true }, { other: 1 }]],
    use(flag, holder) { return holder.other && flag.isReady ? holder.added : "new"; },
    change(flag, holder) { holder.added = "new"; flag.isReady = true; },
    check: isNew,
});

for (const read of ["holder.row", "rows[0]"]) {
    atEachNode(`an object that ${read} gives again`, {
        prepare() { },
        make: () => [Array.of(0, 0), { row: { name: "old" } }, Array.of({ name: "old" })],
        use: `use(flags, holder, rows) {
            let name = ${read}.name, isUp = 0;
            for (let i = 0; i < flags.length; ++i) {
                isUp = flags[i];
                name = ${read}.name;
            }
            return isUp ? name : "new";
        }`,
        change(flags, holder, rows) { holder.row = rows[0] = { name: "new" }; flags[1] = 1; },
        check: isNew,
    });
}

var inherited;
const shadowing = { x: "own" };
for (const [create, uncover] of [
    [() => Object.assign(Object.create(inherited), shadowing), object => { delete object.x; }],
    [() => Object.create(shadowing), object => { Object.setPrototypeOf(object, inherited); }],
]) {
    atEachNode(`a folded property of the prototype behind ${uncover}`, {
        prepare() { inherited = Object.assign(Object.create({ }), { a: 0, b: 0, c: 0, d: 0, e: 0, f: 0, x: "old" }); },
        make: () => [create()],
        others: [() => { const object = create(); uncover(object); return [object]; }],
        use(object) { return object.x; },
        change(object) { inherited.x = "new"; uncover(object); },
        check: result => result !== "old",
    });
}

for (const [definition, creation] of [["function () { this.own = 1; }", "new maker"], ["function* () { }", "maker()"]]) {
    const replaced = { };
    atEachNode(`the prototype of ${creation} behind a flag`, {
        prepare(place) { inherited = new Function(`return ${definition}; // ${place}`)(); },
        make: () => [{ isUp: false }, inherited],
        use: `use(flag, maker) { return [flag.isUp, ${creation}]; }`,
        change(flag, maker) { maker.prototype = replaced; flag.isUp = true; },
        check: ([isUp, object]) => !isUp || Object.getPrototypeOf(object) === replaced,
    });
}

atEachNode("the length of arguments behind a flag", {
    prepare() { },
    make: () => [{ isUp: false }, (function () { return arguments; })(1, 2)],
    use(flag, list) { return [list.length, flag.isUp, list.length]; },
    change(flag, list) { list.length = 7; flag.isUp = true; },
    check: ([, isUp, length]) => !isUp || length === 7,
});

atEachNode("what the length of a growable view announces", {
    make: () => [new Int8Array(new SharedArrayBuffer(1, { maxByteLength: 2 })), { table: "old" }],
    use(view, holder) { return [view.length, holder.table, view.length, holder.table]; },
    change(view, holder) { holder.table = "new"; view.buffer.grow(2); },
    check: ([, , length, table]) => length === 1 || table === "new",
});

const isNot = forbidden => result => String(result) !== forbidden;

atEachNode("two stores", {
    make: () => [{ first: 0, second: 0 }],
    use(o) { o.first = 10; o.second = 11; },
    change(o) { delete o.second; o.first = 1; },
    check: (_, o) => o.first !== 10 || o.second === 11,
});

atEachNode("what Map.prototype.delete() finds", {
    prepare() { },
    make: () => [Object.assign(Array.of(1, 2, 3, 4), { length: 3 }), new Map],
    use(list, map) { return [list.length, map.delete(1), list.length]; },
    change(list, map) { list.push(1); map.set(1, 1); },
    check: isNot("3,true,3"),
});

atEachNode("the length of arguments in a loop", {
    prepare() { },
    make: () => [(function () { return arguments; })(1, 2, 3), { z: 0 }, 2],
    use(list, o, turns) { let seen = 0; for (let i = 0; i < turns; ++i) seen = seen * 100 + list.length * 10 + o.z; return seen; },
    change(list, o) { list.length = 0; o.z = 1; },
    check: isNot("3131"),
});

atEachNode("a miss that has been folded", {
    prepare(place) { inherited = { ["u" + place]: 1 }; },
    make: () => [Object.assign(Object.create(inherited), { x: 1 })],
    others: [() => { const o = Object.assign(Object.create(inherited), { x: 1 }); delete o.x; return [o]; }],
    use(o) { return o.x; },
    change(o) { inherited.x = 15; delete o.x; },
    check: isNot("undefined"),
});

const variables = (() => {
    let data, flag;
    return { clear() { data = flag = 0; }, store(n) { data = n | 0; flag = n | 0; data = n + 1 | 0; }, read: () => `${flag},${data}` };
})();
atEachNode("a store that a flag announces and another replaces", {
    make: () => { variables.clear(); return [{ seen: "" }]; },
    use() { variables.store(1); },
    change(o) { o.seen = variables.read(); },
    check: (_, o) => o.seen !== "1,0",
});

const halves = new Float16Array(1), words = new Int32Array(1);
atEachNode("a Float16 in a loop", {
    make: () => { halves[0] = words[0] = 0; return [3]; },
    use(turns) {
        let ahead = 0, isUp = 0;
        do {
            ahead |= isUp > halves[0];
            isUp = words[0];
        } while (turns = turns - 1 | 0);
        return ahead;
    },
    change() { halves[0] = 1; words[0] = 1; },
    check: ahead => !ahead,
});

// Each watchpoint fires once in a realm.
var realm, readInRealm;
for (const [source, change] of [
    ["const isUp = flag.isUp; return [isUp, number.toString];", () => { realm.Number.prototype.toString = "new"; }],
    ["const list = arguments, isUp = flag.isUp; return [isUp, list[number]];", () => { realm.Object.prototype[5] = "new"; }],
]) {
    atEachNode(source, {
        prepare() {
            realm = createGlobalObject();
            readInRealm = new realm.Function("flag", "number", source);
        },
        make: () => [{ isUp: false }, 5],
        use(flag, number) { return readInRealm(flag, number); },
        change(flag) { change(); flag.isUp = true; },
        check: ([isUp, value]) => !isUp || value === "new",
    });
}

atEachNode("a fold behind a join at which an object is materialized", {
    prepare() { inherited = Object.assign(Object.create({ }), { a: 0, b: 0, c: 0, d: 0, e: 0, f: 0, v: "old" }); },
    make: () => [1, { on: false, kept: null }, Object.create(inherited)],
    others: [0, 2].map(path => () => [path, { on: false, kept: null }, Object.create(inherited)]),
    use(path, box, p) {
        const o = { a: 1 };
        if (path > 1)
            return null;
        let on;
        if (path) {
            box.kept = o;
            on = box.on;
        } else
            on = false;
        const v = p.v;
        return { on, v, o };
    },
    change(_, box) { inherited.v = "new"; box.on = true; },
    check: ({ on, v }) => !on || v === "new",
});

const withSetter = { set x(_) { } };
for (const names of [["a"], ["a", "b"]]) {
    const create = name => Object.defineProperty(Object.create(withSetter), name, { value: 1 });
    const relinked = name => [Object.setPrototypeOf(create(name), inherited)];
    atEachNode(`a store to one of ${names.length} structures that always inherits a setter`, {
        prepare(place) { inherited = { ["unique" + names + place]: 1 }; },
        make: meets => meets ? [create("a")] : relinked("a"),
        others: names.map(name => () => relinked(name)),
        use(o) { o.x = 1; },
        change(o) { Object.defineProperty(inherited, "x", { set(_) { } }); Object.setPrototypeOf(o, inherited); },
        check: (_, o) => !Object.hasOwn(o, "x"),
    });
}

atEachNode("a method of an object whose structure is watched, behind a flag", {
    prepare(place) { inherited = Object.assign(Object.create({ }), { ["unique" + place]: 0, method: () => "old" }); },
    make: () => [Object.assign(Object.create(inherited), { own: 1 }), { isUp: false }],
    use(o, flag) { return [o.own, flag.isUp, o.method()]; },
    change(o, flag) { o.method = () => "new"; flag.isUp = true; },
    check: isNot("1,true,old"),
});

// The store has met too many structures for the parser, so constant folding makes it.
var storeX;
const withX = () => Object.assign(Object.create(inherited), { a: 1, x: 1 });
atEachNode("a store to an object whose prototype gets a setter before it loses the property", {
    prepare(place) {
        inherited = { ["setter" + place]: 1 };
        storeX = new Function("o", "value", `o.x = value; // ${place}`);
        const caller = new Function("o", `storeX(o, 1); // ${place}`);
        noInline(caller);
        for (let i = 0; i < 3000; ++i)
            caller({ ["name" + (i < 1500 ? 0 : i & 31)]: 1 });
    },
    make: () => [withX()],
    others: [() => { const o = withX(); delete o.x; return [o]; }],
    use(o) { storeX(o, o.a); },
    change(o) { Object.defineProperty(inherited, "x", { set(_) { } }); delete o.x; },
    check: (_, o) => !Object.hasOwn(o, "x"),
});

// A tail call that has become a jump enters a closure that has just been made, while the code takes its function or its scope for the only one.
// For the scope, the point behind the poll of the next turn would do as well.
var makeSteps, steps, strangers;
for (const closuresInScope of [1, 2]) {
    atEachNode(`a recursive tail call with ${closuresInScope} closures in a scope`, {
        prepare(place) {
            makeSteps = new Function("name", `"use strict"; // ${place}
                let calls = 0;
                const all = [];
                for (var i = 0; i < ${closuresInScope}; ++i)
                    all.push((link, isLast) => { if (isLast) return ++calls && name; const next = link.called = link.next; return next(link, true); });
                return all;`);
            steps = makeSteps("first");
            noInline(steps[0]);
            strangers = closuresInScope === 1 ? [0, 1].map(i => () => i) : steps;
            for (let i = 0; i < 4000; ++i)
                steps[0]({ next: i & 2 ? steps[0] : strangers[i & 1], called: null }, false);
        },
        make: () => [{ next: steps[0], called: null }],
        use(link) { return [steps[0](link, false), link.called]; },
        change(link) { link.next = makeSteps("second")[0]; },
        check: ([name, called]) => name === (called === steps[0] ? "first" : "second"),
    });
}

atEachNode("the first object of a realm that masquerades as undefined", {
    prepare() {
        realm = createGlobalObject();
        readInRealm = new realm.Function("holder", "const value = holder.seen = holder.value; return !value;");
    },
    make: () => [{ value: Map, seen: null }],
    use(holder) { return readInRealm(holder); },
    change(holder) { holder.value = realm.makeMasquerader(); },
    check: (isFalsy, holder) => isFalsy === (holder.seen !== Map),
});

for (const name of ["first", "second"]) {
    atEachNode(`the ${name} exported constant that is replaced, from another realm and behind a flag`, {
        prepare() {
            $vm.forgetOverriddenExports();
            realm = createGlobalObject();
            realm.load("./resources/import-constants.js", "caller relative");
            if (name === "second")
                $vm.overrideExportValue(realm.constants, "first", "new");
            readInRealm = new Function("flag", "namespace", `const before = namespace.${name}, isUp = flag.isUp; return isUp + namespace.${name};`);
        },
        make: () => [{ isUp: "down " }, realm.constants],
        use(flag, namespace) { return readInRealm(flag, namespace); },
        change(flag, namespace) { $vm.overrideExportValue(namespace, name, "new"); flag.isUp = "up "; },
        check: isNot("up old"),
    });
}
