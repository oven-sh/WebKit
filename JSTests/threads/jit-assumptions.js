//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/hot-races.js", "caller relative");

// What the compiler folds to a constant, or assumes behind a watchpoint.
raceHotCode({
    prototypes: {
        script: `class Base { method() { return 1; } get getter() { return 1; } }
            Base.prototype.data = 1;
            class Derived extends Base { viaSuper() { return super.data; } }
            const second = { method: () => 2, data: 2, absent: 2, get getter() { return 2; } };
            const override = object => Object.defineProperties(object, Object.getOwnPropertyDescriptors(second))`,
        subjects: lines`
            new Derived
            Object.create(new Derived)
            Object.setPrototypeOf([1], Derived.prototype)`,
        reads: lines`
            x.data
            x.method()
            x.getter
            x.absent
            "absent" in x
            x.viaSuper()
            x instanceof Base
            Object.getPrototypeOf(Derived.prototype) === Base.prototype
            (new Derived).data`,
        changes: lines`
            Base.prototype.data = 2; Base.prototype.method = () => 2; Base.prototype.data = 3
            override(Base.prototype)
            override(Derived.prototype)
            override(x)
            delete Base.prototype.data; delete Base.prototype.method; delete Base.prototype.getter; Base.prototype.other = 9
            Object.setPrototypeOf(Derived.prototype, second)
            Object.setPrototypeOf(Derived.prototype, new Proxy(second, { }))
            Object.prototype.absent = 2; Object.defineProperty(Base, Symbol.hasInstance, { value: () => false })`,
    },
    megamorphic: {
        script: `const base = { a: 1 }, middle = Object.create(base), shapes = Array.from({ length: 30 }, (_, i) => ({ __proto__: middle, ["p" + i]: i }));
            const get = object => object.a, getByKey = (object, key) => object[key], has = object => "b" in object`,
        rehearse: "for (const object of shapes) get(object), getByKey(object, 'a'), has(object)",
        subjects: ["shapes[0]"],
        reads: lines`
            get(x)
            getByKey(x, "a")
            has(x)`,
        changes: lines`
            middle.a = 2; base.b = 2
            delete base.a; base.b = 9
            Object.setPrototypeOf(middle, { a: 2, b: 2 })`,
    },
    polyProto: {
        script: `function makeClass() { function C() { this.own = 1; } C.prototype.a = 1; return C; }
            const get = object => object.a, classes = Array.from({ length: 30 }, makeClass)`,
        rehearse: "for (const C of classes) get(new C)",
        subjects: ["classes[29]"],
        reads: ["get(new x)"],
        changes: ["x.prototype = { a: 2 }", "x.prototype.a = 2; delete x.prototype.a"],
    },
    // The thread that publishes the change may have found the watchpoint fired by one that is not done with it.
    twoWriters: {
        script: `var variable = 1;
            const closure = (a => ({ get: () => a, set(value) { a = value; } }))(1), base = { method: () => 1 }, object = Object.create(base);
            function together(store)
            {
                const gate = { arrivals: 0 };
                const run = () => {
                    Atomics.add(gate, "arrivals", 1);
                    for (let spins = 0; Atomics.load(gate, "arrivals") < 2 && spins < 1e5; ++spins) { }
                    store();
                };
                new Thread(run);
                run();
            }`,
        reads: ["variable + closure.get() + object.method()"],
        changes: ["variable = 2", "closure.set(2)", "base.method = () => 2"].map(store => `together(() => ${store})`),
    },
    secondClosure: {
        script: "const close = value => () => value, first = close(null), regExp = Object.assign(/a/, { exec: first }); noInline(first)",
        reads: lines`
            regExp.exec()?.length
            regExp.test("a")`,
        changes: ["close([])", "regExp.exec = close([])"],
    },
    firstStore: {
        script: "var a",
        reads: ["(value => value?.field ?? value)(a)"],
        changes: ["a = { field: 1 }; a = 0x41414141"],
    },
    construction: {
        script: `function Point() { this.a = 1; }
            Point.prototype.kind = 1;
            class Pixel extends Point { }
            const Bound = Point.bind()`,
        subjects: ["new Point"],
        reads: lines`
            (new Point).kind
            (new Bound).kind
            (new Pixel).b
            Object.hasOwn(new Point, "a")
            x instanceof Point
            Point.name`,
        changes: lines`
            Point.prototype = { kind: 2 }
            Object.defineProperty(Point.prototype, "a", { set(value) { this.b = 2; } })
            Object.setPrototypeOf(Pixel, function () { this.b = 2; }); Object.defineProperty(Point, "name", { value: "Other" })`,
    },
    ...Object.fromEntries(["var a = 1", "let a = 1", "globalThis.a = 1", "eval('var a = 1')"].map(script => [script, {
        script,
        reads: lines`
            a
            a | 0
            globalThis.a`,
        changes: lines`
            a = 2; a = 3.5; a = "four"
            globalThis.a = 2
            for (const i of Array(200).keys()) globalThis["p" + i] = 9; a = 2
            delete globalThis.a; globalThis.other = 9
            Reflect.defineProperty(globalThis, "a", { get: () => 2 })`,
    }])),
    declarations: {
        script: "globalThis.a = 1; function f() { return 1; }",
        reads: lines`
            a
            f()
            typeof b`,
        changes: lines`
            loadString("var a = 2, b = 2"); loadString("function f() { return 2 }")
            globalThis.b = 2; f = () => 2`,
    },
    shadowedGlobal: {
        script: "globalThis.a = 1",
        reads: ["a"],
        changes: ["try { loadString('let a = null.a') } catch { }"],
    },
    closures: {
        subjects: lines`
            (a => ({ get: () => a, set(value) { a = value; } }))(1)
            (function (a) { return { get: () => a, set: value => arguments[0] = value }; })(1)
            (function (a) { return { get: () => arguments[0], set: value => a = value }; })(1)
            (a => ({ get: () => a, set(value) { eval("a = value"); } }))(1)
            (scope => { with (scope) return { get: () => a, set(value) { scope.a = value; } }; })({ a: 1 })
            (function* () { let a = 1; yield { get: () => a, set(value) { a = value; } }; })().next().value`,
        reads: lines`
            x.get()
            x.get() | 0
            x.get.call()
            x.get.apply(null, [])`,
        changes: lines`
            x.set(2)
            x.set(2); x.set(3.5); x.set("four")
            x.other = makeSubject(); x.other.set(2); x.get = x.other.get
            x.get = Math.abs.bind(null, 2); fullGC()
            x.get = 0x41414141`,
    },
    ...Object.fromEntries([
        ["Math.abs(-1)", "Math.abs = () => 2"],
        ["Math.abs(-1)", "Math = { abs: () => 2 }"],
        ["'a'.charCodeAt(0)", "String.prototype.charCodeAt = () => 2"],
        ["'a'[1]", "String.prototype[1] = 2"],
        ["'' + new String('a')", "String.prototype.valueOf = () => 2"],
        ["(1).toString()", "Number.prototype.toString = () => 2"],
        ["'a'.replace('a', 'b')", "String.prototype.replace = () => 2"],
        ["/a/.test('a')", "RegExp.prototype.exec = () => null"],
        ["'a'.replace(/a/, 'b')", "RegExp.prototype[Symbol.replace] = () => 2"],
        ["'a'.search(/a/)", "RegExp.prototype[Symbol.search] = () => 2"],
        ["[...x].length", "Array.prototype[Symbol.iterator] = function* () { }"],
        ["Math.max(...x)", "Array.prototype[Symbol.iterator] = function* () { }"],
        ["(([first]) => first)(x)", "x.values().__proto__.next = () => ({ done: true })"],
        ["(() => { for (const element of x) return element; })()", "x[Symbol.iterator] = function* () { }"],
        ["(() => { for (const key in { }) return key; })()", "Object.prototype.key = 2"],
        ["[...new Set(x)].length", "Set.prototype[Symbol.iterator] = function* () { }"],
        ["new Set(x).size", "Set.prototype.add = () => { }"],
        ["x.slice().isOther", "Array.prototype.constructor = class extends Array { isOther = true }"],
        ["x.map(a => a).isOther", "Object.defineProperty(Array, Symbol.species, { value: class extends Array { isOther = true } })"],
        ["'' + x", "Array.prototype.join = () => 2"],
        ["Object.prototype.toString.call(x)", "Array.prototype[Symbol.toStringTag] = 'Other'"],
        ["new Int8Array(1).length", "Object.defineProperty(Int8Array.prototype, 'length', { value: 2 })"],
        ["(() => 1).call()", "Function.prototype.call = () => 2"],
        ["Math.abs.bind().length", "Object.defineProperty(Math.abs, 'length', { value: 2 })"],
        ["x[0] == null", "x[0] = makeMasquerader()"],
    ].map(([read, change], index) => [`built-in ${index}`, { script: "", subjects: ["[1, 2]"], reads: [read], changes: [change] }])),
});
