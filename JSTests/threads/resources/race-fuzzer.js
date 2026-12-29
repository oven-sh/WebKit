// Races random operations on the same objects. Whatever they return or throw is fine, as long as it is a JavaScript value that
// the program could have made. A crash, a hang or a lost write is a bug.
//
//   jsc --useJSThreads=1 resources/race-fuzzer.js -e 'fuzzRaces({ seed: 1, rounds: 1e4, verbose: true })'
//
// A round is a function of its seed, the last one printed. Pass that seed with `rounds: 1, repeat: 1e3` to run it again.
//
// With a `tier`, as $vm.currentTier() numbers it, each thread first tries to get the operations there on objects of its own, and
// they run in short loops. That needs low thresholds. The result says how many racing operations began in each tier.
//
// In the texts below x is the object that the threads race on and y is the one before it. V() is some value, P() a primitive,
// K() a key, I() an index, N(n) a number below n, and F a callback that may run another operation. $K and $I are chosen once.
// $M calls some method of x.
// A line that starts with + leaves alone what the threads store under their own keys and indices, which each one checks.

const fuzzRaces = (() => {
    const lines = ([text]) => text.split("\n").map(line => line.trim()).filter(Boolean);

    const onProperties = lines`
        + x.$K
        + x[K()]
        + x.$K = V()
        + x[K()] = V()
        + x.$K ??= V()
        { x.other = y; y.other = x; }
        + x.$K++
        + x.$K()
        + x["p" + N(200)] = V()
        + { for (let i = 0; i < 140; ++i) x["p" + i] = i; }
        + { for (let i = 0; i < 20; ++i) delete x["p" + N(140)]; }
        + { x.a = 1; x.b = V(); x.c = 2.5; x.d = V(); x.e = 5; x.f = 6; x.g = V(); x.h = 8; }
        + [x.a, x.b, x.c, x.d, x.e, x.f, x.g, x.h]
        + delete x.$K
        + delete x[K()]
        + "$K" in x
        + K() in x
        + Object.hasOwn(x, K())
        + Object.prototype.hasOwnProperty.call(x, K())
        + Object.prototype.propertyIsEnumerable.call(x, K())
        + Object.prototype.toString.call(x)
        + Object.prototype.__lookupGetter__.call(x, K())
        + Object.prototype.__defineGetter__.call(x, K(), F)
        + Object.defineProperty(x, K(), { get: F, set: F, configurable: true, enumerable: true })
        + Object.defineProperty(x, "$K", { get: F, configurable: true })
        + Object.defineProperty(x, "$K", { value: V(), writable: true, configurable: true, enumerable: true })
        + Object.defineProperty(x, K(), { value: V(), writable: !N(2), configurable: !!N(8), enumerable: !N(2) })
        + Object.defineProperties({ }, x)
        + Object.defineProperty({ }, "a", x)
        + Object.getOwnPropertyDescriptor(x, K())
        + Object.getOwnPropertyDescriptors(x)
        + Object.keys(x)
        + Object.values(x)
        + Object.entries(x)
        + Object.getOwnPropertyNames(x)
        + Object.getOwnPropertySymbols(x)
        + Reflect.ownKeys(x)
        + Reflect.get(x, K(), y)
        + Reflect.set({ }, K(), V(), x)
        + Object.assign({ }, x)
        + Object.assign({ }, x, y)
        + Object.assign(x, { a: V(), e: V(), h: V() })
        Object.assign(x, y)
        Object.assign(y, x)
        + ({ ...x })
        + ({ z: 1, ...x, ...y })
        + { const { a, b, ...rest } = x; return rest; }
        + { const all = []; for (const key in x) all.push(x[key], key in x, x.hasOwnProperty(key)); return all; }
        { for (const key in x) x[key] = V(); }
        + { for (const key in Object.create(x)) F(); }
        + JSON.stringify(x)
        + JSON.stringify([x, y], null, 1)
        + JSON.stringify(x, (key, value) => (F(), value))
        + Object.isFrozen(x) || Object.isSealed(x) || Object.isExtensible(x)
        N(4) || Object.freeze(x)
        N(4) || Object.seal(x)
        N(4) || Object.preventExtensions(x)
        + Object.getPrototypeOf(x)
        Object.setPrototypeOf(x, y)
        Object.setPrototypeOf(y, x)
        + Object.setPrototypeOf(x, Object.create(Object.getPrototypeOf(x)))
        + { const child = Object.create(x); let value; for (let i = 0; i < 6; ++i) value = child.$K; return value; }
        + { for (let i = 0; i < 3; ++i) Object.create(x).$K = V(); }
        + ({ __proto__: x, f() { super.$K = 1; return super.$K; } }).f()
        + { with (x) return $K; }
        + { with (x) { var $K = V(); } }
        + new Stamp(x)
        + Stamp.use(x, V())
        + x + ""
        + +x
        + x == y
        + y instanceof x
        + new Proxy(x, { })[K()] = V()
        + Object.keys(new Proxy(y, x))
        + Atomics.add(x, "$K", 1)
        + Atomics.compareExchange(x, "$K", x.$K, V())
        + Atomics.load(x, K())
        + new WeakRef(x).deref()
        + { Promise.resolve(x); }
        N(8) || Thread.restrict(x)`;

    const onElements = lines`
        + x[I()]
        + x.length
        + { const all = []; for (let i = 0; i < 40; ++i) all[i] = x[i]; return all; }
        + x[8 + I()] = V()
        + x[8 + I()] = N(9)
        + x[8 + I()] = 1.5
        { for (let i = 0; i < 40; ++i) x[i] = i; }
        { for (let i = 0; i < x.length && i < 40; ++i) x[i] = V(); }
        x[I()] = V()
        + x[8 + N(1500)] = V()
        { x[9] = y; y[9] = x; }
        + N(8) || (x[100001] = V(), x.length = 20)
        delete x[I()]
        + delete x[8 + I()]
        + I() in x
        x.length = I()
        + x.length = 8 + N(300)
        x.length = 0
        N(4) || Object.defineProperty(x, "length", { writable: false })
        + Object.defineProperty(x, 8 + I(), { get: F, set: F, configurable: true })
        + Object.defineProperty(x, 8 + I(), { value: V(), writable: !N(2), configurable: true, enumerable: true })
        + [].push.call(x, V())
        + { for (let i = 0; i < 30; ++i) [].push.call(x, i); }
        + [].push.call(x, 1.5, V(), 2)
        [].pop.call(x)
        [].shift.call(x)
        [].unshift.call(x, V())
        [].unshift.call(x, 1, 2, 3)
        [].splice.call(x, I(), I())
        [].splice.call(x, I(), N(3), V(), V())
        [].reverse.call(x)
        [].sort.call(x)
        [].sort.call(x, () => N(3) - 1)
        [].fill.call(x, V())
        [].copyWithin.call(x, I(), I())
        + [].slice.call(x, N(3))
        + [].concat(x)
        + [].concat.call(x, y)
        + [].concat.call(x, V(), y, x)
        + [].join.call(x, N(2) ? "" : "--")
        + [].toString.call(x)
        + [].indexOf.call(x, V())
        + [].lastIndexOf.call(x, V())
        + [].includes.call(x, V())
        + [].includes.call(x, "a")
        + [].map.call(x, F)
        + [].filter.call(x, F)
        + [x, [y]].flat(2)
        + [].toSorted.call(x)
        + [].toReversed.call(x)
        + [].toSpliced.call(x, I(), 1, V())
        + [].with.call(x, N(3), V())
        + [...x]
        + [1, ...x, ...y]
        + Array.from(x)
        + Array.from(x, F)
        + Array.of(...x)
        + ((...all) => all).apply(null, x)
        + Reflect.construct(Array, x).length
        + { const [a, b, ...rest] = x; return [a, b, rest]; }
        + { const all = []; for (const value of x) all.push(value); return all; }
        + [...[].entries.call(x)]
        + new Set(x)
        + new Map([x, y])
        + Object.fromEntries([x, y])
        + Object.groupBy(x, P)
        + new Float64Array(x).length
        + Int32Array.from(x).length
        + new Uint8Array(400).set(x)
        + { Promise.all(x); }
        + String.raw({ raw: x }, 1)
        + { Math.sumPrecise(x); }
        + JSON.stringify({ a: 1 }, x)
        + Reflect.ownKeys(new Proxy({ }, { ownKeys: () => x }))
        + Atomics.exchange(x, 8 + I(), V())`;

    const onIterators = lines`
        x.next(V())
        [x.next(), x.next(), x.next()]
        x.return(V())
        x.throw(V())
        [...x]
        { for (const value of x) return value; }
        { const [a, b] = x; return [a, b]; }
        Array.from(x)
        x.map(F).take(3).toArray()
        (function* () { yield* x; })().next()`;

    // A Proxy refuses new prototypes, because a cycle through one is allowed and makes some built-in functions loop.
    const kinds = {
        object: {
            lanes: "key",
            make: lines`
                ({ })
                ({ a: 1, b: V() })
                ({ a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: 7, h: 8 })
                ({ get a() { return F(); }, set a(value) { }, b: 1, value: 1 })
                { const o = { }; for (let i = 0; i < 7 + N(8); ++i) o["p" + i] = i; o.a = o.b = o.c = 1; return o; }
                { const o = { a: 1, b: 2 }; for (let i = 0; i < 140; ++i) o["p" + i] = i; return o; }
                { const o = { a: 1, b: 2, c: 3 }; for (let i = 0; i < 140; ++i) { o["p" + i] = i; delete o["p" + (i - 1)]; } return o; }
                Object.create(null)
                Object.create({ a: 1, get b() { return 2; }, __proto__: { c: 3 } })
                new (class { a = 1; #b = 2; c() { return this.#b; } })
                new Stamp({ })
                JSON.parse('{"a":1,"b":[1,2],"c":"x"}')
                new String("abc")
                new Proxy({ a: 1 }, { setPrototypeOf: () => false })`,
            operations: onProperties,
        },
        array: {
            lanes: "index",
            make: lines`
                []
                [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
                [1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5]
                ["a", "b", "c", "d", "e", "f", "g", "h", "i"]
                [V(), V(), , V(), S(), S()]
                new Array(I())
                Array.from({ length: N(200) }, (_, i) => i)
                Array.from({ length: N(200) }, (_, i) => i + 0.5)
                Array.from({ length: N(200) }, V)
                new Array(1200).fill(1)
                { const a = [1, 2, 3]; a[200000] = 1; a.length = 12; return a; }
                { const a = Array.from({ length: 150 }, P); a.a = a.b = 1; a.shift(); return a; }
                /(a)(?<b>b)/d.exec("ab")
                "a,b,c,d".split(",")
                Object.keys({ a: 1, b: 2, c: 3 })
                new (class extends Array { })(1, 2, 3)
                ({ 0: 1, 1: 2, length: 2, [Symbol.iterator]: [].values })`,
            operations: onElements,
        },
        arguments: {
            lanes: "index",
            make: lines`
                (function (a, b) { return arguments; })(1, V(), 3)
                (function (a, b) { arguments.a = () => a = b; return arguments; })(1, V(), 3)
                (function () { "use strict"; return arguments; })(1, V(), 3)
                (function f() { return f.arguments; })(1, V(), 3)`,
            operations: [...onElements, ...lines`
                + x.callee
                + delete x.callee
                Object.defineProperty(x, N(3), { writable: false })`],
        },
        function: {
            lanes: "key",
            make: lines`
                function f(a, b) { this.a = a; this.b = b; }
                new Function("a", "'use strict'; let n = " + N(1e6) + "; function g() { return n++; } class C { #a = 1; static b = g(); } new C; switch (a) { case 'a': case 'bc': return g; } return [1, 2].map(g), /a+/.test(a), String.raw\`a\${n}\`;")
                eval("(function* g" + N(1e6) + "(a) { yield () => a; })")
                { let n = 0; return value => n = [n === value]; }
                (function () { eval("var v" + N(4)); return key => eval("var w" + N(40) + " = 1; delete v1; typeof v2"); })()
                class { a = 1; #b() { } static c() { } constructor() { this.#b(); } }
                class extends Stamp { constructor() { super({ }); } }
                class extends Map { }
                class extends Promise { }
                (function f(a) { this.a = a; }).bind({ }, 1).bind(null)
                async function f() { await 1; }
                async function* f() { yield 1; }
                Promise.withResolvers().resolve
                Proxy.revocable({ }, { }).revoke`,
            operations: lines`
                + x(V())
                + x.call({ }, V(), V())
                + x(V())()
                + x(1).next()
                + new x(F)
                + [new x, new x, new x]
                + Reflect.construct([Object, Array, Map, Error, Stamp][N(5)], [], x)
                + new (class extends x { })
                + x.prototype
                + x.prototype = V()
                + x.prototype.$K = V()
                + x.name
                + x.length
                + x.caller
                + delete x.name
                + delete x.length
                + Object.defineProperty(x, N(2) ? "name" : "length", { value: P() })
                + x.toString()
                + x.bind({ }, 1).name
                + ({ }) instanceof x
                + [2, 1].sort(x)
                + "aa".replace(/a/g, x)
                + { Promise.resolve().then(x); }`,
        },
        string: {
            isPrimitive: true,
            make: lines`
                S()
                S() + S() + S()
                { let s = S(); for (let i = 0; i < 30; ++i) s = N(2) ? s + i : i + s; return s; }
                (S() + S()).slice(3, -2)
                "k" + N(1e6)
                "" + N(9) + N(9)
                '{"a":[1,2,"' + S() + '"],"k' + N(1e6) + '":1}'
                typeof y === "string" && y.length < 500 ? y + S() : S()
                typeof y === "string" && y.length > 8 ? y.substring(1) : S()
                [S(), S()].join()`,
            operations: lines`
                x[I()]
                x.charCodeAt(I())
                x === y
                same(x === "11", typeof x === "string" && x.length === 2 && x.startsWith("11"))
                x < y
                (x + y).at(-1)
                ("<" + x + ">").includes("><")
                same(x, [...x].join(""))
                same((x + "!").slice(0, -1), x)
                same(Object.keys({ [x]: 1 })[0], x)
                same(Symbol.for(x), Symbol.for(x.split("").join("")))
                same(JSON.parse(JSON.stringify(x)), x)
                same(new Set([x]).has(x.split("").join("")), true)
                x.slice(I(), -1)
                x in { }
                ({ })[x]
                Symbol(x).description
                JSON.parse(x)
                [x, y].join()
                [x, y].sort()
                [y, "a"].indexOf(x)
                same([y, x].includes(Object.keys({ [x]: 1 })[0]), true)
                { switch (x) { case "a": case "11": return 1; } }
                { +x; parseInt(x); Date.parse(x); }
                x.replace("a", y)
                x.replaceAll(/[a-c]/g, F)
                x.split(N(2) ? "a" : /b/)
                /(b+).*/.exec(x)
                x.startsWith("a") || x.endsWith("1") || x.indexOf("b")
                new RegExp(x).test(y)
                encodeURIComponent(x)
                new Error(x).message`,
        },
        primitive: {
            isPrimitive: true,
            make: lines`
                Symbol(S())
                Symbol.for(S())
                BigInt(N(1e9)) ** 7n`,
            operations: lines`
                x.description
                String(x)
                same(Reflect.ownKeys({ [x]: 1 })[0], typeof x === "symbol" ? x : String(x))
                new Set([x, y]).has(x)
                new WeakMap([[x, y]]).get(x)
                x * x % y`,
        },
        collection: {
            lanes: "entry",
            make: lines`
                new Map
                new Set
                new Map(Array.from({ length: I() }, (_, i) => [i, V()]))
                new Set(Array.from({ length: I() }, V))
                new WeakMap
                new WeakSet`,
            operations: lines`
                + x.set ? x.set(V(), V()) : x.add(V())
                + { for (let i = 0; i < 30; ++i) x.set ? x.set(i, i) : x.add(i); }
                + { for (let i = 0; i < 30; ++i) x.set ? x.set({ }, [i]) : x.add({ }); }
                + { for (let i = 0; i < 30; ++i) x.delete(i); }
                + x.get(V())
                + x.has(V())
                + x.delete(V())
                + x.getOrInsertComputed(V(), F)
                + x.size
                x.clear()
                + x.forEach(F)
                + [...x]
                + [...x.keys()]
                + Array.from(x)
                + Array.from(x.values())
                + { const all = []; for (const entry of x) all.push(entry); return all; }
                + (x.iterator ??= x.entries()).next()
                + new x.constructor(x)
                + Object.fromEntries(x)
                + [x.union(y), y.intersection(x), x.difference(y), y.symmetricDifference(x)]
                + [x.isSubsetOf(y), x.isSupersetOf(y), y.isDisjointFrom(x)]`,
        },
        iterator: {
            make: lines`
                Array.from({ length: I() }, V).entries()
                new Uint8Array(I()).values()
                new Map(Array.from({ length: I() }, (_, i) => [i, V()])).entries()
                new Set(Array.from({ length: I() }, V)).values()
                S()[Symbol.iterator]()
                S().matchAll(/./g)
                new Intl.Segmenter().segment(S())[Symbol.iterator]()
                (function* () { for (const a of [1, 2, 3]) { try { for (const key in { a, b: 2 }) yield [a, key, yield F()]; } finally { yield* "ab"; } } })()
                (function* () { let depth = 0; for (let i = 0; i < 20; ++i) { same(++depth, 1); F(); --depth; yield i; } })()
                [1, 2, 3, 4, 5, 6].values().map(F).flatMap(value => [value, value]).drop(1)
                Iterator.concat([1, 2], new Set([3, 4]))
                Iterator.from({ n: 9, next() { return { done: !(this.n-- > 0) }; } })`,
            operations: onIterators,
        },
        promise: {
            make: lines`
                Promise.withResolvers()
                (class extends Promise { }).withResolvers()
                { const d = Promise.withResolvers(); d.promise = (async promise => { for (const a of [1, 2]) await promise; return V(); })(d.promise); return d; }
                { const all = [0, 1, 2, 3].map(() => Promise.withResolvers()); return { promise: Promise[["all", "any", "race", "allSettled"][N(4)]](all.map(d => d.promise)), resolve: value => all[N(4)].resolve(value), reject: value => all[N(4)].reject(value) }; }
                { const d = { }; d.promise = Promise.resolve({ then(resolve, reject) { d.resolve = resolve; d.reject = reject; } }); drainMicrotasks(); return d; }`,
            operations: lines`
                x.resolve(V())
                (x.resolve(P()), drainMicrotasks())
                x.resolve(y.promise)
                (x.reject(V()), drainMicrotasks())
                x.promise.then(check, check)
                { let calls = 0; const once = () => same(++calls, 1); x.promise.then(once, once); }
                x.promise.finally(F)
                (async () => { try { check(await x.promise); } finally { new Error().stack; } })()
                Promise.all([x.promise, y.promise]).then(check)
                Promise.race([x.promise, y.promise]).then(check)
                Array.fromAsync([x.promise, y.promise])
                drainMicrotasks()`,
        },
        asyncGenerator: {
            make: lines`
                (async function* () { for (const a of [1, 2, 3]) { try { yield await a; } finally { yield F(); } } })()
                (async function* () { yield* [1, Promise.resolve(2)]; yield* (async function* () { yield 3; })(); })()
                (async function* () { let depth = 0; for (let i = 0; i < 20; ++i) { same(++depth, 1); await i; --depth; yield i; } })()`,
            operations: lines`
                x.next(V()).then(check)
                (x.next(), drainMicrotasks())
                x.return(V())
                x.throw(V())
                (async () => { for await (const value of x) check(value); })()
                (async function* () { yield* x; })().next()
                drainMicrotasks()`,
        },
        regExp: {
            lanes: "key",
            make: lines`
                /a(b)?/g
                new RegExp("(?<n>a+)(b*)|" + N(1e6), ["", "g", "y", "giu", "dg", "v"][N(6)])
                new RegExp("(?<=(a))(?:b|(c+))*?\\\\1|" + N(1e6), "g")
                new RegExp("ab" + N(9), "g")`,
            operations: lines`
                + x.exec(S())
                + x.test(S()) && [RegExp.$1, RegExp.lastMatch, RegExp.leftContext]
                + S().replace(x, F)
                + S().replace(x, "$1$<n>$&")
                + S().match(x)
                + S().matchAll(x).take(5).toArray()
                + S().split(x)
                + S().search(x)
                + x.lastIndex = V()
                + x.compile(["(a)(b)(c)?(d)?", "b", "(?<m>.)" + N(99)][N(3)], "g")
                + x.source + x.flags + x
                + new RegExp(x, "i").exec(S())
                + N(8) || Object.defineProperty(x, "lastIndex", { writable: false })`,
        },
        typedArray: {
            hasAnyBits: true,
            make: lines`
                new Uint8Array(I())
                new Float64Array(I())
                new Int32Array(2000)
                new BigInt64Array(I())
                new Uint16Array(new ArrayBuffer(256), 8, 20)
                new Uint8Array(new ArrayBuffer(8192, { maxByteLength: 20000 }))
                new Float32Array(new ArrayBuffer(8192, { maxByteLength: 20000 }), 4096, 20)
                new Int32Array(new SharedArrayBuffer(64, { maxByteLength: 20000 }))
                new DataView(new ArrayBuffer(64, { maxByteLength: 20000 }))
                { const memory = new WebAssembly.Memory({ initial: 1, maximum: 4 }); return Object.assign(new Uint8Array(memory.buffer, 0, 64), { memory }); }`,
            operations: lines`
                x[x.length - 1]
                { for (let i = 0; i < 40; ++i) x[i] = N(99); }
                x[x.length - 1] = V()
                same(x.buffer, x.buffer)
                x.byteLength + x.byteOffset
                x.buffer.resize(N(3) * 4096)
                x.buffer.grow(x.buffer.byteLength + 64)
                N(4) || x.buffer.transfer(I())
                N(4) || x.buffer.transferToFixedLength()
                N(4) || x.memory.grow(1)
                x.buffer.slice(I())
                x.subarray(I()).fill(1)
                new Uint8Array(x.buffer).reverse()
                new DataView(x.buffer).getFloat64(I())
                new Float32Array(x)
                x.set(y)
                x.slice()
                x.sort()
                x.copyWithin(1, 2)
                x.includes(77)
                [...x].length
                x.toBase64()
                Atomics.add(x, I(), 1)
                Atomics.notify(x, 0)`,
        },
        error: {
            lanes: "key",
            make: lines`
                new Error(S(), { cause: V() })
                new AggregateError([1, 2])
                { try { null.a; } catch (error) { return error; } }
                { try { eval("(function f" + N(1e6) + "() { f.g(); })()"); } catch (error) { return error; } }
                { try { eval("a b"); } catch (error) { return error; } }`,
            operations: lines`
                + x.stack
                + [x.line, x.column, x.sourceURL]
                + x.stack = V()
                + delete x.stack
                + Error.captureStackTrace(x)
                + String(x)
                + { try { throw x; } catch (error) { return error; } }`,
        },
        library: {
            hasAnyBits: true,
            make: lines`
                new Date(N(1e9) * 1e3)
                new WeakRef({ })
                new FinalizationRegistry(check)
                new DisposableStack
                new AsyncDisposableStack
                new ThreadLocal
                { const { proxy, revoke } = Proxy.revocable({ a: 1, b: () => revoke() }, { get: Reflect.get, has: F, setPrototypeOf: () => false }); return proxy; }
                new Intl.Collator
                new Intl.DateTimeFormat("en", { dateStyle: "full" })
                new Intl.DisplayNames("en", { type: "language" })
                new Intl.DurationFormat
                new Intl.ListFormat
                new Intl.Locale("en-US-u-ca-gregory")
                new Intl.NumberFormat
                new Intl.PluralRules
                new Intl.RelativeTimeFormat
                new Intl.Segmenter().segment(S())
                Temporal.PlainDate.from("2020-02-03[u-ca=hebrew]")
                Temporal.ZonedDateTime.from("2020-02-03T04:05[Europe/Paris]")
                Temporal.Duration.from({ days: 3 })
                new WebAssembly.Table({ element: "externref", initial: 2 })
                new WebAssembly.Global({ value: "externref", mutable: true })
                new WebAssembly.Instance(new WebAssembly.Module(Uint8Array.fromHex("0061736d010000000105016000017f03020100070501016100000a0601040041070b"))).exports`,
            operations: ["$M", "$M", "$M", "$M", "x.$K()", "x.toLocaleString()"],
        },
        scope: {
            make: lines`
                { let a = 1, b; const c = [1.5]; return { get: () => [a, b, c], set(value) { a = b = value; }, run: text => eval(text) }; }
                (function (a, b) { var c; return { get: () => [a, b, c, ...arguments], set: value => { arguments[N(3)] = c = value; }, run: text => eval(text) }; })(1, 2)
                (function (a) { eval("var b = 1, c = 2"); return { get: () => [a, b, c], set(value) { a = b = value; }, run: text => eval(text) }; })(1)
                { const o = { a: 1, b: 2 }; let c; with (o) return { __proto__: o, get: () => [a, b, c], set(value) { o.a = o.c = b = value; }, run: text => eval(text) }; }
                { const g = (function* (a) { yield { get: () => [a, b, c], set(value) { a = value; g.next(); }, run: text => eval(text) }; let b = yield; for (;;) yield eval("var c, v" + N(40)); })(1); return g.next().value; }
                new (class extends Stamp { #a = 1; static #b; constructor(a, b) { return { get: () => this.#a, set: value => super({ value }), run: text => eval(text) }; } })
                new Function("a", "let b = " + N(1e6) + "; function c() { return b; } return { get: () => [a, b, c], set(value) { b = c = value; }, run: text => eval(text) };")(1)`,
            operations: lines`
                x.get()
                x.set(V())
                x.run("[a, b, c]")
                x.run("$K = " + N(4))
                x.run("delete $K")
                x.run("var $K = typeof v" + N(40))
                x.run("(() => $K + " + N(50) + ")")()
                x.run("class C { static #c = $K; static f() { return #c in C; } } C.f()")
                x.run("Object.defineProperty(arguments, 0, { value: 3, writable: false }); delete arguments[1]")
                x.run("new Error().stack")
                x.run("(strings => strings)\\x60a\\x60")`,
        },
        synchronization: {
            make: lines`
                ({ lock: new Lock, asyncLock: new Lock, condition: new Condition, local: new ThreadLocal, holders: 0, asyncHolders: 0, word: 0, words: new Int32Array(new SharedArrayBuffer(4)) })`,
            hasOnlyItsOperations: true,
            operations: lines`
                x.lock.hold(() => { same(++x.holders, 1); S(); --x.holders; })
                x.lock.hold(() => { throw V(); })
                x.lock.hold(() => { x.condition.notify(); x.condition.notifyAll(); })
                { x.asyncLock.asyncHold(async () => { same(++x.asyncHolders, 1); await 0; --x.asyncHolders; }); }
                { x.asyncLock.asyncHold().then(release => { same(x.asyncHolders, 0); release(); }); }
                { const value = x.local.value = { }; F(); return x.local.value === value; }
                N(4) || (x.thread = new Thread(value => [x.local.value = value, Thread.current.id], V()))
                N(4) || new Thread(() => new Thread(() => { throw x; }).join()).join()
                x.thread?.join()
                { x.thread?.asyncJoin().then(check); }
                Atomics.wait(x, "word", x.word, 0.1)
                Atomics.waitAsync(x, "word", x.word, 1)
                (Atomics.add(x, "word", 1), Atomics.notify(x, "word"))
                Atomics.wait(x.words, 0, 0, 0.1)
                Atomics.waitAsync(x.words, 0, 0, 1)
                Atomics.notify(x.words, 0)
                drainMicrotasks()`,
        },
        // The built-in objects themselves, each made at its first use.
        realm: {
            needsRealm: true,
            hasOnlyItsOperations: true,
            hasAnyBits: true,
            make: lines`
                globalThis
                [Object, Array, Function, String, RegExp, Promise, Map, Set, Uint8Array, Error, Date, Number][$I % 12].prototype
                globalThis[globalNames[N(globalNames.length)]]
                Object.getPrototypeOf([[].values(), new Set().values(), ""[Symbol.iterator]()][N(3)])`,
            operations: lines`
                x.$K = V()
                delete x.$K
                Object.getOwnPropertyDescriptors(x)
                { for (const key of Reflect.ownKeys(x)) { const descriptor = Object.getOwnPropertyDescriptor(x, key); if (!N(9) && delete x[key]) Object.defineProperty(x, key, descriptor); } }
                { for (const key of ["constructor", "next", "exec", "then", Symbol.iterator]) { const value = x[key]; if (value) { x[key] = F; x[key] = value; } } }
                N(20) || Object.defineProperty(x, I(), { get: P, set: P, configurable: true })
                N(20) || (x[I()] = P())
                [({ }).$K, [].$K, "".$K, F.$K, /a/.$K, (1).$K]
                { const a = [1, , 3]; a[I()] = 1.5; a.push(a); return [...a, ...a.slice(1), ...new Set(a), ...S().split(/a/)]; }
                new Uint8Array([1, 2]).slice().map(P)
                { for (const key in [1]) F(); }
                String({ }) + [1] + new Date(0) + JSON.stringify({ a: [] })
                $K
                $K = V()
                (0, eval)("var g" + N(50) + " = 1; function h" + N(50) + "() { } typeof g" + N(50))
                loadString("let l" + N(500) + " = 1; var v" + N(500) + "; typeof l" + N(500))
                new globalThis[globalNames[N(globalNames.length)]](P())`,
        },
    };

    // These stop the other threads.
    const onEverything = lines`
        N(40) || edenGC()
        N(200) || fullGC()
        N(4) || new ArrayBuffer(8).transfer()
        N(4) || /a/.compile("b")`;

    const names = ["a", "b", "c", "h"];
    const globalNames = lines`Array ArrayBuffer AggregateError BigInt Boolean DataView Date Error Float64Array Int32Array Intl Iterator JSON Map Math Number Object Promise Proxy RangeError Reflect RegExp Set String Symbol Uint8Array WeakMap WeakRef WeakSet`[0].split(" ");
    const keys = [...names, ...names, "d", "e", "value", "get", "toJSON", "valueOf", "toString", "constructor", Symbol.toStringTag, Symbol.toPrimitive, Symbol.isConcatSpreadable, Symbol("key")];
    const primitives = [undefined, null, true, NaN, -1, "", "a", "en", "day", 10n, keys.at(-1)];

    function randomFrom(seed)
    {
        let state = Math.imul(seed, 0x9e3779b1) | 1;
        return limit => {
            state ^= state << 13;
            state ^= state >>> 17;
            state ^= state << 5;
            return (state >>> 1) % limit;
        };
    }

    function compile(realm, text, isHot)
    {
        if (isHot)
            text = `{ let outcome; for (let turns = enter($vm.currentTier()); turns--;) ${text.startsWith("{") ? text : `outcome = (${text});`} return outcome; }`;
        return realm.eval(`((x, y, { V, P, K, I, N, F, S, Stamp, check, same, globalNames, enter }) => ${text})`);
    }

    const membersOf = holder => Object.getOwnPropertyNames(holder).filter(name => /^[a-z]\w*$/i.test(name) && !/^(constructor|wait|waitAsync|compile|instantiate)$/.test(name));

    const callees = [];
    for (const path of [...globalNames, "Atomics", "Temporal", ...["Intl", "Temporal"].flatMap(name => membersOf(globalThis[name] ?? { }).map(member => `${name}.${member}`))]) {
        const holder = path.split(".").reduce((object, name) => object?.[name], globalThis) ?? { };
        if (typeof holder === "function")
            callees.push(`new ${path}`);
        if (path !== "Math")
            callees.push(...membersOf(holder).filter(name => typeof holder[name] === "function").map(name => `${path}.${name}`));
    }
    for (const receiver of ["[1, 2, 3]", "[1.5, , 'a']", "'aab1'", "/a/g", "new Set([1, 2])", "new Map([[1, 2]])", "new Float64Array(300)", "(() => { })", "new Intl.ListFormat()"]) {
        const holder = Object.getPrototypeOf(eval(receiver));
        callees.push(...membersOf(holder.BYTES_PER_ELEMENT ? Object.getPrototypeOf(holder) : holder).map(name => `${receiver}.${name}`));
    }

    function callOfBuiltin(random)
    {
        const operands = Array.from({ length: 1 + random(3) }, () => ["V()", "I()", "F", "y", "x", "({ })"][random(6)]);
        operands[random(2) ? 0 : random(operands.length)] = "x";
        return `{ ${callees[random(callees.length)]}(${operands.join(", ")}); }`;
    }

    function callOfMethod(sample, random)
    {
        let members = [];
        for (let holder = Object(sample); !members.length;) {
            holder = Object.getPrototypeOf(holder) ?? Object.prototype;
            members = membersOf(holder);
        }
        const name = members[random(members.length)];
        const operands = Array.from({ length: random(4) }, () => ["V()", "V()", "I()", "I()", "F", "y", "S()", "({ days: 1 })"][random(8)]);
        return `{ const member = x.${name}; return typeof member === "function" ? member.call(x, ${operands}) : member; }`;
    }

    // Calls the function a number of times, each with a little more stack left.
    function atEndOfStack(func)
    {
        let height = 0;
        (function descend() {
            try {
                descend();
            } catch { }
            try {
                if (++height < 120 && !(height % 3))
                    func();
            } catch { }
        })();
    }

    function runRound(seed, kindNames, iterations, log, tier, operationsByTier)
    {
        const random = randomFrom(seed);
        const pick = list => list[random(list.length)];
        const kindName = pick(kindNames);
        const kind = kinds[kindName];
        const realm = kind.needsRealm || !random(4) ? createGlobalObject() : globalThis;
        const lanes = random(3) ? undefined : kind.lanes;
        const Stamp = realm.eval(`(class extends (class { constructor(o) { return o; } }) { #a = 1; #b() { } static use(o, value) { o.#b(); o.#a = value; return #a in o && o.#a; } })`);
        const shared = { x: undefined, y: undefined, isCutShort: false, failure: undefined };
        const fail = message => shared.failure ??= message;
        let operations = [];

        function contextFor(N)
        {
            let fuel = 0;
            const I = () => N(4) ? N(10) : N(40);
            const S = () => "aabcd abb" + N(1000) + (N(4) ? " caab-cab" : " あab😀");
            const P = () => N(2) ? N(30) : N(2) ? N(30) + 0.5 : N(3) ? primitives[N(primitives.length)] : S();
            const F = () => {
                if (fuel > 0 && !N(3)) {
                    --fuel;
                    operations[N(operations.length)](shared.x, shared.y, context);
                }
                return P();
            };
            const V = () => N(3) ? P() : N(2) ? { a: N(9) } : N(2) ? [N(9)] : N(2) ? { valueOf: F, toString: F } : F.bind();
            const checkValue = value => {
                // A pointer that is taken for a double is a denormal.
                if (typeof value === "number" && value && Math.abs(value) < 1e-300 && !kind.hasAnyBits)
                    fail(`got ${value}`);
                if (typeof value === "object" && value !== null && Object(value) !== value)
                    fail("got a cell of the engine");
                if (typeof value === "string")
                    value.charCodeAt(0);
            };
            const check = value => {
                checkValue(value);
                if (Array.isArray(value)) {
                    for (let i = 0; i < 40 && i < value.length; ++i)
                        checkValue(value[i]);
                } else if (typeof value === "object" && value) {
                    checkValue(value.a);
                    checkValue(value.value);
                }
            };
            const same = (a, b) => a === b || shared.isCutShort || fail(`${String(a)} is not ${String(b)}`);
            const enter = tier => {
                context.entries[tier]++;
                return N(2) ? 1 : 3;
            };
            const context = { V, P, K: () => keys[N(keys.length)], I, N, F, S, Stamp, check, same, globalNames, enter, entries: [0, 0, 0, 0], refuel() { fuel = 2; } };
            return context;
        }

        const fill = text => text.replace(/^\+ /, "").replaceAll("$K", pick(names)).replaceAll("$I", random(1000));
        const makerText = fill(pick(kind.make));
        const maker = compile(realm, makerText);
        const make = context => {
            const made = maker(undefined, shared.x, context);
            // The operations on the length keep it at 8 or more.
            if (lanes === "index" && made.length < 8)
                made.length = 8;
            return made;
        };
        try {
            shared.x = make(contextFor(random));
            shared.y = make(contextFor(random));
        } catch (error) {
            // Not in this build.
            if (error.name === "ReferenceError")
                return;
            throw error;
        }

        const texts = Array.from({ length: 2 + random(4) }, () => {
            if (lanes)
                return fill(pick((random(4) || lanes === "entry" ? kind.operations : onProperties).filter(text => text.startsWith("+ "))));
            const choice = kind.hasOnlyItsOperations ? 9 : random(11);
            if (choice === 10 && !kind.isPrimitive && !kind.hasAnyBits)
                return callOfBuiltin(random);
            const text = !choice ? "$M" : kind.isPrimitive || choice > 2 ? pick(kind.operations) : pick(random(4) ? onProperties : onElements);
            return text === "$M" ? callOfMethod(shared.x, random) : fill(text);
        });
        if (!random(6))
            texts.push(pick(onEverything));
        operations = texts.map(text => compile(realm, text, tier > 0));
        const lifetime = pick([2, 4, 12, 40]);

        // Only one thread stores into a lane. Each mark says which one, and is greater than the one before.
        const count = 2 + random(3);
        const laneOfMark = value => typeof value === "number" && value >= 1e6 ? Math.floor(value / 1e6) - 1 : undefined;
        const loadText = pick(["x@", "x@", "x@", "Object.create(x)@", "Object.getOwnPropertyDescriptor(x, key)?.value", "({ ...x })@", "Object.fromEntries(Object.entries(x))@"]);
        const storeText = pick(["x@ = mark", "x@ = mark", "Object.assign(x, { [key]: mark })", "Object.defineProperty(x, key, { value: mark, writable: true, enumerable: true, configurable: true })"]);
        const laneOf = Array.from({ length: lanes ? count : 0 }, (_, index) => {
            if (lanes === "entry") {
                const key = { };
                return { store: (x, mark) => x.set ? x.set(key, mark) : x.add(key), remove: x => x.delete(key), load: (x, mark) => x.set ? x.get(key) : x.has(key) ? mark : undefined };
            }
            const [key, place] = lanes === "key" ? [`lane${index}`, `.lane${index}`] : [index + 4, `[${index + 4}]`];
            return realm.eval(`key => ({ store: (x, mark) => ${storeText}, remove: x => delete x@, load: x => ${loadText} })`.replaceAll("@", place))(key);
        });
        const removesMarks = !random(2);
        const description = `seed ${seed}, ${kindName}${lanes ? `, lanes (${storeText}, ${loadText})` : ""}${realm === globalThis ? "" : ", new realm"}: ${makerText}\n${texts.map(text => `    ${text}`).join("\n")}`;
        log(description);

        // Returns what checks the lanes after an operation.
        function markLane(x, index, step, N)
        {
            const mark = removesMarks && !N(3) ? undefined : (index + 1) * 1e6 + step;
            if (mark)
                laneOf[index].store(x, mark);
            else
                laneOf[index].remove(x);
            const other = N(count);
            const before = laneOf[other].load(x);
            return () => {
                if (laneOf[index].load(x, mark ?? 0) !== mark)
                    fail("a write was lost");
                const after = laneOf[other].load(x);
                if ((laneOfMark(after) ?? other) !== other || laneOfMark(x.a) !== undefined)
                    fail("got the value of another property");
                if (laneOfMark(before) === other && (after === undefined ? !removesMarks : !(after >= before)))
                    fail("an old value came back");
            };
        }

        // An operation that is cut short must leave the object usable. What the texts count is off afterwards.
        const mayCutShort = !lanes && kindName !== "synchronization";
        // Nothing can catch what a microtask throws.
        const overflowsStack = mayCutShort && !random(10) && !description.includes("drainMicrotasks");
        const stepOfTermination = mayCutShort && globalThis.$vm && !random(8) ? random(iterations >> 2) : -1;
        shared.isCutShort = overflowsStack || stepOfTermination >= 0;

        function warmUp(operation, context)
        {
            const deadline = Date.now() + 500;
            for (let i = 0; i < 2000 && !context.entries.slice(tier).some(Boolean) && Date.now() < deadline; ++i) {
                try {
                    operation(make(context), make(context), context);
                } catch { }
            }
            context.entries.fill(0);
        }

        const gate = { waiting: count };
        function run(index)
        {
            const N = randomFrom(seed * 8 + index + 1);
            const context = contextFor(N);
            if (tier)
                operations.forEach(operation => warmUp(operation, context));
            if (Atomics.sub(gate, "waiting", 1) === 1)
                Atomics.notify(gate, "waiting");
            for (let waiting; waiting = Atomics.load(gate, "waiting");)
                Atomics.wait(gate, "waiting", waiting);

            const deadline = Date.now() + iterations / 4;
            for (let i = 0; i < iterations && Date.now() < deadline; ++i) {
                let { x, y } = shared;
                // Two objects are locked in both orders.
                if (!N(5)) {
                    const other = x;
                    x = y;
                    y = other;
                }
                context.refuel();
                if (!index && i === stepOfTermination)
                    $vm.terminateThreads();
                if (overflowsStack && !N(30))
                    atEndOfStack(() => operations[N(operations.length)](shared.x, shared.y, context));
                try {
                    const checkLanes = lanes && markLane(x, index, i, N);
                    try {
                        context.check(operations[N(operations.length)](x, y, context));
                    } finally {
                        checkLanes?.();
                    }
                } catch { }
                try {
                    if (!N(lifetime)) {
                        shared.x = make(context);
                        shared.y = x;
                    }
                } catch { }
            }
            context.entries.forEach((entries, tier) => Atomics.add(operationsByTier, tier, entries));
        }
        const threads = Array.from({ length: count - 1 }, (_, index) => new Thread(run, index + 1));
        run(0);
        for (const thread of threads) {
            try {
                thread.join();
            } catch (error) {
                if (stepOfTermination < 0)
                    throw error;
            }
        }
        // A thread that an earlier round has not joined was terminated too, and no other starts until it has ended.
        for (const deadline = Date.now() + 60000; stepOfTermination >= 0; sleepSeconds(0.001)) {
            try {
                new Thread(() => { }).join();
                break;
            } catch (error) {
                if (!(error instanceof RangeError) || Date.now() > deadline)
                    throw error;
            }
        }
        drainMicrotasks();
        if (shared.failure)
            throw new Error(`${shared.failure}: ${description}`);
    }

    return function fuzzRaces({ seed = 1, rounds = 100, repeat = 1, iterations = 400, only = Object.keys(kinds), verbose = false, tier = 0 } = { })
    {
        const operationsByTier = [0, 0, 0, 0];
        for (let i = 0; i < rounds * repeat; ++i)
            runRound(seed + i % rounds, only, iterations, verbose && i < rounds ? printErr : () => { }, tier, operationsByTier);
        return operationsByTier;
    };
})();
