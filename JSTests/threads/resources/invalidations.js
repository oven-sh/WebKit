// The space "random invalidations" of interleavings.js. A function runs one random statement, and has folded a variable that has nothing to do with it.
// Another thread writes that variable between two nodes, so the code leaves at its next invalidation point. No result or effect may differ for that.

function makeSpacesOfInvalidations({ setAwake, withMeetings, callWithMeetings, takeGapsLeft })
{
    const choices = ([text]) => text.trim().split(/\n *| ## /);

    // An @ is a hole for: i an integer, x an index, n a number, s a string, b a boolean, v any value, o an object, a an array, t a typed array, k a key,
    // p the name of a property, f a function, g a BigInt, r a RegExp, I an iterable, P a promise, S a statement.
    const leaves = {
        i: choices`i ## j ## j ## ci ## 1 ## 3 ## h`,
        x: choices`(i & 3) ## (j & 3) ## (j & 7) ## 0 ## 1`,
        n: choices`n ## cn ## 0.5 ## j`,
        s: choices`s ## cs ## "ab" ## names[i & 3] ## "a,b c"`,
        b: choices`(i & 1) ## (j > 2) ## (i % 7 == 0)`,
        v: choices`v ## cv ## i ## s ## n ## null ## undefined ## loud[i & 1] ## loud[0]`,
        o: choices`o ## o ## q ## inst ## lo ## poly[i & 1] ## poly[j & 3] ## poly[i % 24] ## loud[0] ## loud[i & 1] ## loud[i & 3] ## loud[i % 3] ## twins[i & 1]`,
        a: choices`ai ## ai ## ad ## ac ## la ## arrs[i % 3] ## holey`,
        t: choices`ti ## tf ## tu ## tr ## tas[i % 3]`,
        k: choices`"a" ## names[i & 3] ## names[j & 7] ## sym ## ("k" + (i & 3)) ## (j & 3) ## loud[0]`,
        p: choices`a ## a ## b ## c ## z`,
        f: choices`id ## add ## fn ## bound ## fns[i & 3] ## Math.max ## sloppy ## rest ## tail ## tick`,
        g: choices`3n ## BigInt(j) ## (2n ** 70n)`,
        r: choices`re ## plain ## plain ## /a(b)?/ ## /[ab]/g ## /a/y ## /b/`,
        S: choices`h = h * 31 + @i | 0 ## see(@v)`,
        I: choices`iters[0] ## iters[i & 1] ## iters[i % 3] ## iters[3] ## iters[4] ## i % 3 ? iters[4] : ai ## i % 3 ? iters[3] : ai ## i % 3 ? iters[i & 1] : ai ## gen(tick()) ## ai ## set`,
        P: choices`settled ## Promise.resolve(i) ## (async () => 1)()`,
    };
    const forms = {
        i: choices`
            @i + @i | 0 ## @i - @i ## @i & @i ## @i ^ @v ## ~@v ## @v & @v ## @v << @v ## @v >> @v ## @v >>> @v ## @i << 2 ## @i >> 1 ## @i >>> 0 ## @i % 5 ## @n | 0
            @v | @v ## Math.imul(@i, @i) ## Math.clz32(@i) ## +@b ## @a.length ## @s.length ## @t.length ## @t.byteOffset + @t.buffer.byteLength ## @s.charCodeAt(@x)
            @s.codePointAt(@x) ## @s.indexOf(@s) ## @s.lastIndexOf(@s) ## @s.search(@r) ## @s.localeCompare(@s) ## @a.indexOf(@v) ## ai.indexOf(@i) ## ai[@x]
            ti[@x] ## @o.a ## o.b++ ## ci++ ## --ci ## m.size + set.size ## parseInt(@s) ## dv.getInt16(@x, true) ## dv.byteLength ## date.getFullYear()
            date.getUTCDate() ## date.getMilliseconds() ## re.lastIndex ## Atomics.add(ti, @x, @i) ## Atomics.sub(ti, @x, 1) ## Atomics.and(ti, @x, @i)
            Atomics.or(tu, @x, @i) ## Atomics.xor(ti, @x, @i) ## Atomics.exchange(ti, @x, @i) ## Atomics.compareExchange(ti, @x, @i, @i) ## Atomics.load(ti, @x)
            Atomics.store(ti, @x, @i) ## @a.push(@i) ## ac.push(@v, @v) ## @a.unshift(@i) ## inst.bump() ## @f.length ## gv ## gl ## gp ## gv++ ## ++gl ## gp++`,
        x: choices`@i & 3 ## @i & 7 ## j`,
        n: choices`
            @n + @n ## @n * @i ## @i / @i ## @n % 3 ## -@n ## @v - @v ## @v * @v ## @v / @v ## @v % @v ## -@v ## +@v ## Number(@v) ## @x ** @x ## @x ** 2
            @i * 4096 + @i ## Math.abs(@n) ## Math.sign(@n) ## Math.min(@n, @i) ## Math.max(...@a) ## Math.fround(@n) ## Math.f16round(@n) ## Math.round(@n)
            Math.floor(@n) ## Math.ceil(@n) ## Math.trunc(@n) ## Math.sqrt(@n) ## Math.sin(@n) ## ad[@x] ## @t[@x] ## dv.getFloat64(32) ## date.getTime() ## v++
            v--`,
        s: choices`
            @s + @s ## @s + @i + @s ## "" + @v ## \`a\${@v}b\${@s}\` ## String(@v) ## typeof @v ## @s.slice(@x) ## @s.substring(@x, 5) ## @s.substr(1, @x)
            @s.charAt(@x) ## @s.toLowerCase() ## @s.toUpperCase() ## @s.trim() ## @s.valueOf() ## @s.concat(@s) ## @s.replace(@r, @s) ## @s.replace("a", @s)
            @s.replaceAll("b", "c") ## @s.replace(@r, id) ## String.fromCharCode(@i & 511) ## String.fromCodePoint(@i & 0x1ffff) ## @x.toString(16)
            @x.toString(j + 2) ## @a.join() ## Object.prototype.toString.call(@v) ## Symbol(@s).toString() ## Symbol().toString() ## "a" + @v + "b" + @v
            id.toString() ## @f.name ## "" + new String(@s) ## "" + JSON.stringify(@o) ## /(.)b/.test(@s) ? RegExp.$1 : ""`,
        b: choices`
            @i < @i ## @n <= @n ## @v > @v ## @s >= @s ## @i >>> 0 < @i >>> 0 ## @i >>> 0 <= @i >>> 0 ## @v == @v ## @v === @v ## @s === @s ## @v == null
            Object.is(@v, @v) ## (!@v) ## Boolean(@v) ## "@p" in @o ## @k in @o ## @x in @a ## @o.hasOwnProperty(@k) ## Object.hasOwn(@o, @k) ## @o instanceof A
            @v instanceof Custom ## @o instanceof ctors[i & 3] ## A.has(@o) ## Array.isArray(@v) ## ArrayBuffer.isView(@v) ## typeof @v == "undefined"
            typeof @v == "object" ## typeof @v == "function" ## typeof @v == "number" ## typeof @v == "boolean" ## typeof @v == "string" ## isNaN(@v) ## isFinite(@v)
            Number.isNaN(@v) ## Number.isFinite(@v) ## Number.isInteger(@v) ## Number.isSafeInteger(@v) ## @r.test(@s) ## @r.global ## @s.startsWith(@s)
            @s.endsWith("b") ## @a.includes(@v) ## m.has(@v) ## set.has(@k) ## m.delete(@k) ## set.delete(@k) ## ws.has(@o) ## delete @o.@p ## delete @o[@k]
            Math.random() < 2 ## Date.now() > 0 ## Atomics.isLockFree(@x)`,
        v: choices`
            @i ## @n ## @s ## @b ## @o ## @a ## @o.@p ## @o[@k] ## @a[@x] ## @a.at(-1) ## @s[@x] ## @s.at(@x) ## @v?.a ## @v ?? @v ## @v + @v ## @b ? @v : @v
            @f(@v, @v) ## @f(@v) ## @f(...@a) ## @f(1, ...@a) ## @f.call(@o, @v) ## @f.apply(@v, @a) ## @a.pop() ## @a.shift() ## m.get(@k) ## m.get(@v) ## wm.get(@o)
            inst.m(@v) ## inst.g ## inst.up(@k, @v) ## Reflect.get(@o, @k, @o) ## @r.exec(@s) ## @s.match(@r) ## @s.match("a") ## gen(@v).next().value
            it.next(@v).value ## m.keys().next().value ## set.values().next().value ## @a.reduce(add, 0) ## "" + @g ## proxy.@p ## proxy[@k] ## arguments[@x]
            arguments.length ## globalThis.gv ## eval("j + ci") ## (() => @v)() ## (function (a) { a = @i; return arguments[0]; })(1)
            (function (a) { arguments[0] = 2; return () => a; })(@v)() ## (function () { "use strict"; return arguments; })(@v, 1)[@x]
            (function () { return typeof this; }).call(@v)`,
        o: choices`
            { a: @i, b: @v } ## { a: @i, [@k]: @v } ## { ...@o } ## { __proto__: @o, c: @v } ## { get a() { return j; }, set a(x) { cv = x; } }
            { get b() { return 1; }, set c(x) { } } ## { get [@k]() { return 1; }, set [@k](x) { }, [@k]() { } } ## new A(@v) ## new B(@i) ## new F(@v)
            new F(...@a) ## new ctors[i & 3](@v) ## Reflect.construct(F, [@v], A) ## new (class extends A { [@k] = 1; })(@v) ## Object.create(@o)
            Object.assign({ }, @o) ## Object.assign(@o, { b: @v }) ## Object(@v) ## new Proxy(@o, { }) ## (({ a, ...r }) => r)(@o)`,
        a: choices`
            [@i, @i] ## [@n, 0.5] ## [@v, @v] ## [1, 2, 3] ## [] ## [...@a, @v] ## [...@s] ## [...set] ## [...m] ## new Array(@x) ## new Array(4) ## @a.slice(@x)
            @a.concat(@a) ## @a.concat(@i) ## @a.splice(@x, 1) ## @a.map(id) ## @a.filter(id) ## @a.reverse() ## @a.fill(@i, 2) ## [@x, @x, 2].sort((a, b) => a - b)
            Array.from(@t) ## Object.keys(@o) ## Object.values(@o) ## Object.getOwnPropertyNames(@o)
            [Reflect.ownKeys(@o).length, Object.getOwnPropertySymbols(@o).length] ## @s.split(",") ## @s.split(@r) ## [...@s.matchAll(/a/g)] ## ((...r) => r)(@v, @v)`,
        t: choices`new Int32Array(@x) ## new Float64Array(@a) ## new Uint8Array(new ArrayBuffer(8)) ## @t.subarray(1)`,
        k: choices`@x ## @s.slice(0, 1)`,
        f: choices`
            x => @v ## @f.bind(null, @v) ## function () { return add.apply(this, arguments); } ## (...r) => add(...r)
            function () { "use strict"; return fn.apply(this, arguments); } ## function () { "use strict"; return fn(...ai); }`,
        g: choices`@g + @g ## @g * @g ## @g - @g ## @g / 3n ## @g ** 2n ## -@g ## @g & @g ## @g << 2n`,
        r: choices`new RegExp(names[i & 3], "g")`,
        S: choices`
            see(@v) ## see(@s) ## see(@a) ## see(@o) ## see(@n) ## h = h * 31 + @i | 0 ## h = h * 3 + (@b ? 1 : 2) | 0 ## n = @n ## s = @s.slice(-40) ## v = small(@v)
            lo = @o ## la = @a.slice(0, 9) ## ci = @i | 0 ## cn = @n ## cs = @s.slice(-40) ## cv = small(@v) ## @o.@p = @i | 0 ## @o.@p = small(@v)
            @o[@k] = small(@v) ## @a[@x] = @i | 0 ## ad[@x] = +@n ## ac[@x] = small(@v) ## ai[ai.length] = j ## @a.length = @x ## @t[@x] = @n ## ti.set(tu, 0)
            dv.setInt32(@x, @i) ## dv.setFloat64(32, @n) ## date.setTime(@i * 1e3) ## re.lastIndex = @x ## m.set(@k, @i) ## set.add(@k) ## wm.set(@o, @i)
            ws.add(@o) ## inst.g = @i ## proxy.@p = @i ## see(new Map().set(@v, 1).size + new Set().add(@v).size + new WeakMap().has(o) + new WeakSet().has(o))
            see(Object.getPrototypeOf(@o) === A.prototype) ## Object.defineProperty(@o, @k, { value: @i, writable: true, configurable: true, enumerable: true })
            Object.defineProperty(@o, "z", { get: id, configurable: true })
            { const w = { }; w.a = w.b = w.c = w.d = w.e = w.f = w.g = @i; const u = []; u.a = u.b = u.c = u.d = u.e = j; @S; if (@b) lo = w, la = u; }
            { const w = { a: @v }, u = new Array(2), f = () => w.a; u[0] = j; u[1] = i; @S; h += u[1]; if (@b) see(f()), see(u), see(f); }
            { const a = @a, x = a[1]; @S; see(x); see(a[1]); } ## { const w = @o, x = w.a; @S; see(x); see(w.a); } ## if (@b) @S; else @S
            for (let k = 0; k < 3; k++) @S ## { const a = @a; for (let k = 0; k < a.length && k < 6; k++) { h = h + a[k] | 0; @S; } }
            { let c = 0; for (const e of @a) { see(e); @S; if (++c > 4) break; } } ## for (const [k, e] of m) see(k), see(e) ## for (const e of set) see(e)
            for (const e of @s) h += e.length ## for (const e of gen(@v)) see(e) ## m.forEach(see) ## set.forEach(see)
            { const w = @o; for (const k in w) see(w[k]), see(k in w), see(w.hasOwnProperty(k)), w[k] = j; } ## { const [x, y = 1] = @a; see(x); see(y); }
            switch (@v) { case 0: @S; case 1: h++; break; case 2: h--; } ## switch (@s) { case "a": @S; case "ab": h++; break; case "b": h--; }
            try { if (@b) throw @v; @S; } catch (e) { see(e); } finally { h++; } ## try { raise(@b); } catch (e) { @S; } ## with (@o) see(typeof a), ci = j
            Promise.resolve(@v).then(see) ## Promise.reject(@i).catch(see) ## new Promise((y, n) => @b ? y(j) : n(j)).then(see, see)
            (async x => { see(await x); return x; })(@v).then(see)
            (async () => { for await (const e of (async function* () { yield j; yield* [1]; })()) see(e); })() ## { let g = @g; g++; g--; see(g); }
            { const a = function* () { yield j; }, b = async () => j, c = async function* () { }, e = @a.values(), p = new Promise(id); @S; if (@b) see(a().next().value), b().then(see), see(c), see(e.next().value), see(p); }
            see(this === globalThis), see(globalThis.gp) ## { const w = { get a() { return j; }, [@k]: 1, set b(x) { ci = j; } }; w.b = w.a; }
            see((function self(k) { "use strict"; return k > 0 ? self(k - 1, @i) : arguments.length; })(@x))
            try { const c = 1; if (@b) c++; } catch (e) { see(e); } ## see(add(...[...@a, 1])) ## eval("{ function hoisted() { } }") ## lock.hold(() => { @S; })
            local.value = @i, see(local.value) ## for (const x of @I) see(x) ## for (const x of @I) break ## { const [x, y] = @I; see(y); } ## see([...@I])
            see(@f(...@I)) ## see(new Set(@I).size) ## @P.then(tick) ## @P.then(tick, tick).catch(tick) ## @P.finally(tick) ## Promise.resolve(@v).then(tick)
            (async () => tick(await @P))() ## new Promise(r => r(tick())).then(tick) ## for (const k in @o) tick() ## see(@o.@p += 1) ## see(@o[@k]++)
            see(@o.@p ??= tick()) ## @a.forEach(tick) ## { const { a, b } = @o; see(b); }`,
    };

    // One bytecode can look up several properties, and call what it finds. A point is most easily misplaced where one of those has an effect and a later one is folded.
    // So D is one of two objects of the same structure that follow all such protocols, and each property is of a random kind. K is 0 in the first and 1 in the second.
    const protocols = {
        drawnResults: { done: "position > 2", value: "K" },
        drawnIterators: { next: "() => (tick(), drawnResults[++position & 1])", return: "() => (tick(), q)" },
        drawn: {
            "[Symbol.iterator]": "() => (tick(), position = 0, drawnIterators[K])", "[Symbol.hasInstance]": ["() => tick() > K", "Function[Symbol.hasInstance]"], "[Symbol.toPrimitive]": "() => tick() + K",
            valueOf: "() => tick() + K", toString: "() => names[tick()]", then: "resolve => resolve(tick())", prototype: "A.prototype", length: "1 + K", 0: "K", a: "K", b: "K",
            get: "() => tick() + K", has: "() => tick() > K", set: "() => (tick(), true)",
        },
    };
    leaves.D = choices`drawn[0] ## drawn[i & 1] ## drawn[i & 1]`;
    forms.S.push(...choices`
        for (const x of @D) see(x) ## for (const x of i % 3 ? @D : ai) h++ ## for (const x of @D) break ## { const [x, y] = @D; see(y); } ## see([...@D]) ## see(@f(...@D))
        see(@f.apply(null, @D)) ## see(inst instanceof drawnFunctions[i & 1]) ## see(@D + @D) ## see(@D < @v) ## see(o[@D]) ## o[@D] = j ## see(@D.a + @D.b) ## see({ ...@D })
        see(new Proxy(o, @D).a) ## see(drawnProxies[i & 1].a) ## see(@k in drawnProxies[i & 1]) ## drawnProxies[i & 1][@k] = j ## Promise.resolve(@D).then(see)
        (async () => { for await (const x of @D) see(x); })() ## for (const x of (function* (d) { yield* d; })(@D)) see(x)`);

    function drawProtocols(pick, kinds)
    {
        return Object.entries(protocols).map(([name, properties]) => {
            const own = [], inherited = [], values = [];
            for (const [key, value] of Object.entries(properties)) {
                const kind = pick(["own getter", "own getter", "inherited getter", ...key === "done" ? [] : ["own", "inherited"], .../done|next|iterator/.test(key) ? [] : ["absent", "absent"]]);
                const held = key === "done" ? value : `${name}${values.push(pick([value].flat()))}_K`;
                kinds.push(`${key}: ${kind}`);
                if (kind !== "absent")
                    (kind.startsWith("own") ? own : inherited).push(kind.endsWith("getter") ? `get ${key}() { return tick(), ${held}; }` : `${key}: ${held}`);
            }
            const both = text => [0, 1].map(k => text.replaceAll("K", k));
            return `const ${values.map((value, i) => both(`${name}${i + 1}_K = ${value}`))}, ${name}Base = { ${both(`${inherited}`)[0]} }, ${name} = [${both(`{ __proto__: ${name}Base, ${own} }`)}];`;
        }).join("\n") + `
            let position = 0;
            const drawnProxies = drawn.map(handler => new Proxy(o, handler));
            const drawnFunctions = drawn.map(x => Object.defineProperties(() => { }, { prototype: { value: A.prototype }, ...Object.getOwnPropertyDescriptors(drawnBase), ...Object.getOwnPropertyDescriptors(x) }));`;
    }

    // Programs take the forms in turn. Statements have the most effects and invalidation points, so they come three times.
    const outermost = [...forms.S, ...forms.S, ...Object.entries(forms).flatMap(([type, list]) => list.map(form => type === "S" ? form : `see(${form})`))];

    const fill = (form, depth, random) => form.replace(/@(\w)/g, (_, type) => {
        const text = fill(random.pick(depth > 0 && forms[type] && random.percent(/[oatkxfr]/.test(type) ? 30 : 70) ? forms[type] : leaves[type]), depth - 1, random);
        return type === "S" ? `do { ${text}; } while (0)` : /^[a-z]+$/.test(text) ? text : `(${text})`;
    });

    function programAt(number)
    {
        const random = randomFrom(number), { below, pick } = random;
        const statement = fill(outermost[number % outermost.length], below(3), random), kinds = [];
        return { statement, kinds, declarations: statement.includes("drawn") ? drawProtocols(pick, kinds) : "", calls: 150 + below(24), turns: pick([1, 1, 2]) };
    }

    // tick() counts an effect, and see() logs a value.
    const sourceOf = ({ statement, declarations, turns }) => `var gv = 1; let gl = 2; globalThis.gp = 3; (atEnd => {
        let unrelated = 1, log = [], effects = 0, ci = 1, cn = 1.5, cs = "abc", cv = 2, fn;
        const shown = x => Object(x) === x ? typeof x : Object.is(x, -0) ? "-0" : String(x).slice(0, 50);
        function see(x) { log.push(x instanceof Error ? x.name : Array.isArray(x) ? [x.length, x[0], x[1], x[2], x[3]].map(shown) : x && typeof x === "object" ? [x.a, x.b].map(shown) : shown(x)); }
        const tick = () => ++effects & 3, small = x => typeof x === "string" ? x.substring(0, 30) : Object(x) === x ? q : x;
        const id = fn = x => x, add = (a, b) => a + b, bound = add.bind(null, 1), rest = (...r) => r[1], fns = [id, add, bound, rest];
        function sloppy() { return arguments[arguments.length - 1]; }
        function tail(a, b) { "use strict"; return fn(b, a); }
        function raise(b) { if (b) null.a; }
        function* gen(x) { yield x; yield 1; }
        function F(a) { this.a = a; this.b = 1; }
        class A {
            #p = 0; constructor(a) { this.a = a; } #m() { return this.#p++; } bump() { return this.#m(); } m(x) { return x; }
            get g() { return this.#p; } set g(x) { this.#p = x | 0; } static has(x) { return #p in x && #m in x; }
        }
        class B extends A { b = 2; up(k, x) { super.c = super[k] = small(x); return super[k] ?? super.g; } }
        const names = ["a", "b", "c", "ab", "z", "d", "e", "f"], sym = Symbol(), ctors = [A, B, F, Object], Custom = { [Symbol.hasInstance]: tick };
        const lock = { hold: f => new Lock().hold(f) }, local = new ThreadLocal, re = /a+/g, plain = /a+/, date = new Date(1e12), settled = Promise.resolve(1);
        const o = { a: 1, b: 2, c: 3 }, q = { b: 1, a: 2 }, inst = new B(1), poly = Array.from({ length: 24 }, (_, k) => ({ ["x" + k]: 0, a: k, b: 1 }));
        const ai = [1, 2, 3, 4, 5, 6, 7, 8], ad = ai.map(x => x + 0.5), ac = [1, "b", null, 4], holey = [1, , 3], arrs = [ai, ad, ac, holey];
        const ti = new Int32Array(8), tf = new Float64Array(8), tu = new Uint8Array(8), tas = [ti, tf, tu];
        const tr = new Int32Array(new ArrayBuffer(32, { maxByteLength: 64 })), dv = new DataView(new ArrayBuffer(40));
        const m = new Map([["a", 1], [1, 2]]), set = new Set(["a", 2]), wm = new WeakMap([[o, 1]]), ws = new WeakSet([o]);
        const proxy = new Proxy(o, { get: (t, k) => (tick(), t[k]) }), it = (function* () { for (let k = 0; ;) yield k++; })();
        const loud = [
            { get a() { return tick(); }, set a(x) { tick(); }, b: 1, valueOf: tick, toString: tick },
            { x: 1, get a() { return tick(); }, get b() { return tick(); }, set b(x) { tick(); }, valueOf: tick },
            { a: 1, b: 2 },
            new Proxy({ a: 1 }, { get: (t, k) => (tick(), t[k]), set: () => (tick(), true), has: (t, k) => (tick(), k in t) }),
        ];
        // These have one structure, and different functions.
        const twins = [{ get a() { return tick(); }, set a(x) { tick(); }, valueOf() { return tick(); } }, { get a() { return -tick(); }, set a(x) { effects += 2; }, valueOf() { return 1 + tick(); } }];
        const results = [{ get done() { return tick(), false; }, get value() { return tick(); } }, { get done() { return tick(), true; }, get value() { return -tick(); } }];
        const bare = [{ get done() { return tick(), false; } }, { get done() { return tick(), true; } }];
        const iters = [
            class { constructor(d) { this.d = d; } get done() { return tick(), this.d; } get value() { return tick(); } },
            class { constructor(d) { this.value = 1; this.d = d; } get done() { return tick(), this.d; } },
            class { constructor(d) { this.done = d; this.value = 2; } },
            function (d) { return results[+d]; },
            function (d) { return bare[+d]; },
        ].map(Step => ({ n: 0, [Symbol.iterator]() { return tick(), this.n = 0, this; }, next() { return tick(), new Step(++this.n > 2); }, return() { return tick(), { }; } }));
        ${declarations}
        const isInTier = ${requiredTier > 2 ? "$vm.ftlTrue" : "$vm.dfgTrue"};
        function hot(i) {
            const began = isInTier();
            let h = unrelated & 0, n = i / 2, s = names[i & 3], v = i, lo = q, la = ac, j = i & 3;
            ${turns > 1 ? "for (const end = j + 2; j < end; ++j)" : ""} { ${statement}; }
            atEnd(began, isInTier());
            return [h, n, s, v, lo, la];
        }
        // Otherwise it would make no difference whether the last call stores or deletes once, twice or never.
        function refill() {
            for (let k = 0; k < 3; ++k) { while (arrs[k].length < 4) arrs[k].push(arrs[k].length); }
            for (const x of [o, q, inst]) x.a = 11, x.b = 12, x.c = 13;
            m.clear(); set.clear(); wm.delete(q); ws.delete(q);
            for (const k of ["a", "b", 1, 2, sym]) m.set(k, 14), set.add(k);
            ai[0] = ac[0] = ci = cv = 15; ad[0] = cn = 1.5;
            ti.fill(16); tf.fill(17); tu.fill(18); dv.setFloat64(0, 1); dv.setFloat64(32, 1);
            log = [];
        }
        function finish(result) {
            drainMicrotasks();
            [result].flat().concat(ci, cn, cs, cv, ...m, ...set, re.lastIndex, +date, inst.g, effects, gv, gl, gp, it.next().value).forEach(see);
            for (const x of [o, q, inst, ...poly, ...loud, ...arrs])
                log.push([wm.get(x), +ws.has(x), ...Reflect.ownKeys(x).slice(-12).flatMap(k => [k, Reflect.getOwnPropertyDescriptor(x, k).value])].map(shown));
            log.push(...tas, tr, new Uint8Array(dv.buffer));
            return log.join("|");
        }
        [see, shown, refill].forEach(func => (noDFG(func), noInline(func)));
        noInline(hot);
        return { hot, refill, finish, invalidate() { unrelated = 2; } };
    })`;

    // These need not get to the tier in 50,000 calls.
    const mayStayCold = /hoisted|raise|instanceof ctors|\(Math\.max\)|a = holey; for/;
    const manyGaps = 1e9;
    let scripts = 0, end;
    function atEnd(beganInTier, endedInTier)
    {
        end = { beganInTier, endedInTier, gapsLeft: takeGapsLeft() };
    }
    noDFG(atEnd);
    noInline(atEnd);

    function run(program, gap, lateInARow)
    {
        const { hot, refill, finish, invalidate } = createGlobalObject().loadString(`${sourceOf(program)} // ${++scripts}`)(atEnd);
        let lastCallInTier;
        setAwake(0);
        for (let i = 0; i < program.calls; ++i) {
            end = { };
            withMeetings(hot, [i]);
            if (end.beganInTier)
                lastCallInTier = i;
            drainMicrotasks();
            refill();
        }
        setAwake(1);
        end = { gapsLeft: manyGaps };
        const { result, didMeet, wasLate } = callWithMeetings(hot, [program.calls], gap, invalidate, lateInARow);
        return { ...end, lastCallInTier, didMeet, wasLate, outcome: finish(result) };
    }

    function firstDifference(outcome, expected)
    {
        let at = 0;
        while (outcome[at] === expected[at])
            ++at;
        return [outcome, expected].map(text => JSON.stringify(text.slice(Math.max(at - 30, 0), at + 30))).join(" in place of ");
    }

    function search(program, counts)
    {
        // Code that exits in the warm-up takes longer to settle. And a last call that is the first to enter the tier, in a loop, has not begun in it.
        let alone = run(program, manyGaps);
        while (program.calls < (alone.lastCallInTier ? 1000 : 50000) && (alone.endedInTier === false || alone.beganInTier === false && !alone.lastCallInTier))
            alone = run(program = { ...program, calls: program.calls * 7 }, manyGaps);
        // Some never does, and is thrown away again and again.
        const hasReachedTier = alone.lastCallInTier;
        if (alone.beganInTier === false && hasReachedTier)
            alone = run(program = { ...program, calls: alone.lastCallInTier }, manyGaps);
        if (alone.beganInTier === false && !hasReachedTier && !mayStayCold.test(program.statement))
            return ["cold", "in the warm-up"];

        // A long program gets some 80 of its gaps, and the next of its form gets others.
        const stride = Math.ceil((manyGaps - alone.gapsLeft + 1) / 80);
        let verdict = "exits";
        for (let gap = 1 + program.calls % stride, lateInARow = 0; gap <= 80 * stride; gap += lateInARow ? 0 : stride) {
            const { outcome, didMeet, wasLate, beganInTier, endedInTier } = run(program, gap, lateInARow);
            if (outcome !== alone.outcome)
                return ["wrong", `at gap ${gap}: ${firstDifference(outcome, alone.outcome)}`];
            if (!didMeet)
                break;
            counts.meetings++;
            // The call may also be slow because it compiles, so only one that has stayed in its code is repeated.
            lateInARow = wasLate && endedInTier && lateInARow < 5 ? lateInARow + 1 : 0;
            if (alone.endedInTier && beganInTier && !endedInTier)
                verdict = "right";
        }
        return [verdict];
    }

    // The space "random facts" evaluates an expression behind the read of a flag, which the other thread raises after a change that matters to the expression.
    // Nobody lists what the compiler folds or keeps: changes are drawn until one makes a difference.
    const hasEffects = /\+\+|--|delete|\.(push|pop|shift|unshift|splice|reverse|fill|bump|up)\(|Atomics\.(?!load)|assign\((?!\{ \})|\bit\.|loud|twins|tick|Custom|\bre\b|RegExp\.\$|random|now|eval/;
    const expressions = Object.entries(forms).flatMap(([type, list]) => /[Sxkf]/.test(type) ? [] : list).filter(form => !hasEffects.test(form));
    const holders = choices`
        Object.prototype ## Array.prototype ## String.prototype ## Number.prototype ## Function.prototype ## RegExp.prototype ## Map.prototype ## Set.prototype ## WeakMap.prototype
        WeakSet.prototype ## Date.prototype ## DataView.prototype ## Symbol.prototype ## BigInt.prototype ## ArrayBuffer.prototype ## Int32Array.prototype ## Int32Array.prototype.__proto__
        [].values().__proto__ ## m.keys().__proto__ ## set.values().__proto__ ## ""[Symbol.iterator]().__proto__ ## Iterator.prototype ## gen.prototype ## A.prototype ## B.prototype ## F.prototype
        Object ## Array ## String ## Number ## Math ## Reflect ## Atomics ## JSON ## RegExp ## globalThis`;
    const namedHolders = /\b(o|q|inst|ai|ad|ac|holey|ti|tf|tu|tr|dv|m|set|wm|ws|plain|date|id|add|bound|rest|sloppy|gen|A|B|F|proxy)\b/g;
    const implicitKeys = choices`
        "a" ## "b" ## "c" ## "z" ## 0 ## 1 ## 2 ## 3 ## 7 ## "length" ## "prototype" ## "constructor" ## "valueOf" ## "toString" ## "toJSON" ## "join" ## "exec" ## "flags" ## "next" ## "return"
        Symbol.iterator ## Symbol.toPrimitive ## Symbol.toStringTag ## Symbol.hasInstance ## Symbol.species ## Symbol.isConcatSpreadable ## Symbol.replace ## Symbol.match ## Symbol.split ## Symbol.search`;
    const changes = choices`
        HOLDER[KEY] = VALUE ## HOLDER[KEY] = VALUE ## delete HOLDER[KEY] ## Object.assign(HOLDER, { added: 1, [KEY]: VALUE }) ## Object.defineProperty(HOLDER, KEY, { get: () => VALUE })
        Object.defineProperty(HOLDER, KEY, { value: VALUE, writable: false }) ## Object.setPrototypeOf(HOLDER, { __proto__: Object.getPrototypeOf(HOLDER), [KEY]: VALUE })`;
    const changesOfState = choices`
        ci = 77 ## cn = 77.5 ## cs = "b,a" ## cv = q ## gv = 77 ## gl = 77 ## gp = 77 ## fn = rest ## inst.g = 77 ## date.setTime(77) ## plain.compile("c") ## dv.setFloat64(32, 77) ## dv.setInt32(1, -1)
        m.clear() ## m.set("b", 77) ## set.clear() ## set.add("b") ## wm.delete(o) ## wm.set(q, 77) ## ws.delete(o) ## ws.add(q) ## tr.buffer.resize(4) ## loadString("let gp = 77")
        HOLDER.buffer.transfer() ## HOLDER.fill(77) ## HOLDER.push(77) ## HOLDER.pop() ## HOLDER.shift() ## HOLDER.length = 0 ## Object.freeze(HOLDER) ## Object.setPrototypeOf(HOLDER, null)`;
    // The last call goes the way of `i % 5`.
    const layouts = choices`
        EARLY FLAG LATE ## EARLY FLAG LATE ## FLAG LATE ## EARLY if (i % 5) FLAG LATE ## EARLY FLAG if (i % 5) LATE ## if (i % 5) { EARLY FLAG } LATE ## EARLY FLAG try { LATE } finally { h++; }
        const sunk = { a: i }; EARLY if (i % 35 === 0) return; if (i % 5) { flag.kept = sunk; FLAG } LATE h = sunk; ## EARLY for (let k = i % 5 ? 0 : 2; k < 2; ++k) FLAG LATE
        for (let k = 0; k < 2; ++k) { FLAG LATE } ## let k = i & 1; do { FLAG LATE } while (++k < 2); ## EARLY FLAG late = (() => EXPRESSION)();`;
    const readsOfFlag = choices`flag.on ## flag.on ## flags[0] ## typedFlags[0] ## isRaised ## "late" in flag ## flags.length > 1 ## Atomics.load(typedFlags, 0)`;

    function instantiateFact({ operands, expression, layout, readOfFlag, change })
    {
        const statement = `let early, isUp = 0, late; ${operands.map((operand, i) => `const operand${i} = ${operand};`).join(" ")}
            const hasMixedOperands = typedFlags[1]; ${layout} atEnd(began, isInTier()); return { isUp, late, early, h, hasMixedOperands }`
            .replace("EARLY", "early = EXPRESSION;").replace("FLAG", `isUp = ${readOfFlag};`).replace("LATE", "late = EXPRESSION;").replaceAll("EXPRESSION", () => `(${expression})`);
        const declarations = `let isRaised = 1, flag = 1, flags = 1; const typedFlags = new Int32Array(2), opaque = x => x; noInline(opaque);
            const raiseFlag = () => { flag.on = flag.late = flags[0] = typedFlags[0] = isRaised = 1; flags.length = 2; };
            const lower = () => { flag = { on: 1, kept: null }; flags = [isRaised]; flag.on = flags[0] = typedFlags[0] = isRaised = 0; };
            globalThis.fact = { lower, raiseFlag, change() { typedFlags[1] = 1; try { ${change}; } catch { } } };`;
        const realm = createGlobalObject(), { hot } = realm.loadString(`${sourceOf({ statement, declarations, turns: 1 })} // ${++scripts}`)(atEnd);
        realm.fact.lower();
        return { hot, ...realm.fact };
    }

    // It calls nothing of the realm that has been changed.
    const showFact = (value, depth = 2) => Object(value) !== value ? `${typeof value} ${String(value)}` : typeof value === "function" || !depth ? typeof value
        : `{ ${Reflect.ownKeys(value).slice(0, 12).map(key => `${String(key)}: ${showFact(Reflect.getOwnPropertyDescriptor(value, key).value, depth - 1)}`)}${depth > 1 ? ` on ${Reflect.ownKeys(Reflect.getPrototypeOf(value) ?? { }).length}` : ""} }`;
    const lateOf = result => typeof result === "string" ? result : showFact(result.late);

    function factAt(number)
    {
        const random = randomFrom(number), { below, pick, percent } = random;
        for (let form = expressions[number % expressions.length], tries = 0; ; form = ++tries < 3 ? form : pick(expressions)) {
            const operands = [], calls = 151 + below(5) * 5 + below(4);
            const expression = form.replace(/@\w/g, hole => {
                const text = fill(hole, +percent(25), random);
                // A RegExp that is used twice would go on from its lastIndex.
                return hole === "@p" || /\/[gy]|"g"/.test(text) || percent(40) ? text : `operand${operands.push(percent(50) ? `opaque(${text})` : text) - 1}`;
            });
            const text = `${expression} ${operands}`.replaceAll(/\blo\b/g, "q").replaceAll(/\bla\b/g, "ac");
            const program = { operands, expression, calls, layout: pick(layouts), readOfFlag: pick(readsOfFlag), warmsRaised: percent(70), change: "" };
            // Both results are shown after the change, which they may refer to.
            const around = (change, layout = program.layout) => {
                const code = instantiateFact({ ...program, change, layout }), first = withMeetings(code.hot, [calls]);
                if (layout === program.layout)
                    code.change();
                return [first, layout === program.layout ? withMeetings(code.hot, [calls]) : first].map(lateOf);
            };
            if (hasEffects.test(text))
                continue;
            const [before] = around(""), named = text.match(namedHolders) ?? holders, words = expression.match(/(?<=\.)\w+|\b[A-Za-z]\w+(?=[(.])/g)?.map(word => `"${word}"`) ?? implicitKeys;
            const candidates = Array.from({ length: 64 }, () => {
                const isOfState = percent(20);
                return pick(isOfState ? changesOfState : changes).replaceAll("HOLDER", pick(isOfState || percent(35) ? named : percent(30) ? holders.slice(0, 2) : holders))
                    .replace("KEY", pick(percent(20) ? words : implicitKeys)).replace("VALUE", pick(choices`77 ## function () { return 77; } ## function () { return 77; } ## q`));
            });
            // Halving finds one that matters with few realms.
            const matters = list => new Set(around(list.map(change => `try { ${change}; } catch { }`).join(" "))).size > 1;
            let list = candidates;
            if (/Error$/.test(before) || !matters(list))
                continue;
            while (list.length > 1)
                list = matters(list.slice(0, list.length / 2)) ? list.slice(0, list.length / 2) : list.slice(list.length / 2);
            // The operands may be from before the change.
            const [stale, after] = around(list[0]), [between] = around(list[0], `fact.change(); ${program.layout}`);
            // It is right to throw if BigInt() changes between two calls, or a proxy's target gets a constant behind the trap.
            if (!/"BigInt"|proxy.*writable/.test(`${text} ${list[0]}`) && stale !== after && stale !== between)
                return { ...program, change: list[0], after, between };
        }
    }

    function searchFact(program, counts)
    {
        const { calls, after, between } = program;
        let hasReachedTier = false;
        function warmed(warmUps)
        {
            const code = instantiateFact(program);
            setAwake(0);
            for (let i = 0; i < warmUps; ++i) {
                if (program.warmsRaised && i % 3 === 1)
                    code.raiseFlag();
                end = { };
                withMeetings(code.hot, [i]);
                code.lower();
                code.isInTier = end.beganInTier ?? code.isInTier;
                hasReachedTier ||= code.isInTier;
            }
            setAwake(1);
            return code;
        }
        const warmUps = [150, 600, 2500, 10000, 50000].find(count => warmed(count).isInTier);
        if (!warmUps)
            return hasReachedTier || mayStayCold.test(program.expression + program.operands) ? ["exits"] : ["cold", "in the warm-up"];

        let verdict = "exits";
        for (let gap = 5, lateInARow = 0; gap < 400; gap += lateInARow ? 0 : 1 + (gap + calls % 32 >> 6) * 2) {
            const { hot, raiseFlag, change } = warmed(warmUps);
            const { result, didMeet, wasLate } = callWithMeetings(hot, [calls], gap, () => void (change(), raiseFlag()), lateInARow);
            if (!didMeet)
                break;
            counts.meetings++;
            const hasThrown = typeof result === "string";
            // A new `let` is declared before it has its value.
            const isInDeadZone = result === "ReferenceError" && program.change.includes("let ");
            if ((hasThrown && !isInDeadZone) || (result.isUp && !result.hasMixedOperands)) {
                if (lateOf(result) !== between && lateOf(result) !== after)
                    return ["wrong", `at gap ${gap}: ${JSON.stringify(lateOf(result))} in place of ${JSON.stringify(between)}`];
                verdict = "right";
            }
            lateInARow = wasLate && !hasThrown && !result.isUp && lateInARow < 3 ? lateInARow + 1 : 0;
            const again = withMeetings(hot, [calls]);
            if (lateOf(again) !== after || !(again.isUp ?? true))
                return ["wrong", `after gap ${gap}: ${JSON.stringify(lateOf(again))} in place of ${JSON.stringify(after)}, and the flag is ${again.isUp}`];
        }
        return [verdict];
    }

    const describe = ({ statement, kinds, turns }) => `${turns > 1 ? "loop: " : ""}${statement} | ${kinds.join(", ")}`;
    const describeFact = ({ operands, expression, change, layout, readOfFlag }) => [expression, operands.join("; "), change, layout.replace("FLAG", `[${readOfFlag}]`)].join(" | ");
    return {
        "random invalidations": { size: outermost.length * 20, programAt, describe, search },
        "random facts": { size: expressions.length * 100, programAt: factAt, describe: describeFact, search: searchFact },
    };
}
