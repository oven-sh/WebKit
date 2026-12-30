// Has four threads run one random function while it tiers up, and checks what it computes. A seed fixes the programs but not the timing.
//
// Run it with the loop at the top of compile-race-fuzzer.js, but with -e "seed = $seed; seconds = 3". These can be set too:
//   kind     A key of `kinds`. By default the seed chooses it.
//   each     Seconds for each function.
//   only     The one round to run.
//   verbose  Print each function before it runs.
//
// The last line counts the functions, those that ran optimized, and those that ran in the FTL.

let state = seed * 2654435761 >>> 0 || 1;
function random(limit) {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) % limit;
}
const pick = list => list[random(list.length)];

// For the generated code.
const fail = (...parts) => { throw new Error("WRONG " + parts.map(String).join(" ")); };
const opaque = x => x;
const words = count => new Int32Array(new SharedArrayBuffer(4 * count));
const getter = function () { return 7; };
const setter = function () { };
const sym = Symbol("s");
const show = o => Reflect.ownKeys(o).map(key => {
    const d = Object.getOwnPropertyDescriptor(o, key);
    const value = Object.is(d.value, -0) ? "-0" : Object(d.value) === d.value ? "o" + d.value.id : d.value;
    return String(key) + ":" + [value, d.writable, d.enumerable, d.configurable, !!d.get, !!d.set];
}).join(" ") + Object.isExtensible(o);
noInline(fail);
noInline(opaque);
noInline(show);

const noteTier = "tier[t] = $vm.ftlTrue() ? 2 : +$vm.dfgTrue();";
const ordinary = "writable: true, enumerable: true, configurable: true";
let round = 0;

// Each gives source that returns the function to call with (i, t): the iteration, and the thread from 0 to 3.
const kinds = {
    // A definition does what the same source does outside the DFG.
    define() {
        const key = pick(['"x"', '"x"', '"x"', '"tag"', '"0"', "1", "sym", '"__proto__"', '"length"', '(i & 1 ? "x" : "y")']);
        const value = () => pick(["i", "i + 0.5", "-0", "{ id: i }", "undefined", '"s"', "opaque(i)", "(i & 1023 ? i : 0.5)"]);
        const flag = () => pick(["true", "true", "false", "!(i & 1)", "1", "undefined", "i & 511"]);
        const fields = () => [
            ...random(3) ? [`value: ${value()}`, `writable: ${flag()}`] : [`get: ${pick(["getter", "undefined", "i & 1023 ? getter : 1"])}`, "set: setter"],
            `enumerable: ${flag()}`,
            `configurable: ${flag()}`,
            random(9) ? "other: 1" : `value: ${value()}`,
        ].filter(() => random(5));
        const literal = () => random(2) ? `{ value: ${value()}, ${ordinary} }` : `{ ${fields()} }`;
        const changeDescriptor = () => pick([
            "", `d.value = ${value()};`, `e.enumerable = ${flag()};`, "opaque(d).configurable = false;", "if (!(i & 255)) e.value = 3;",
            "[d][0].value = 4;", "(function () { arguments[0].value = 5; })(d);", "((...a) => { a[i & 0].value = 6; })(d);",
            "delete d.writable;", "Object.defineProperty(d, 'value', { value: 8 });",
        ]);
        const definition = () => random(2)
            ? `Object.defineProperty(o, ${key}, ${literal()});`
            : `{ let d = ${literal()}, e = d; ${changeDescriptor()} Object.defineProperty(o, ${key}, d); }`;
        const prepare = () => pick([
            "", "Object.freeze(o)", "Object.seal(o)", "Object.preventExtensions(o)", "o[k] = 1",
            ...[
                "value: 1", "value: 1, writable: true", "value: 1, writable: true, enumerable: true", "value: 1, configurable: true",
                "value: 1, writable: true, configurable: true", "get: getter, set: setter, configurable: true", "get: getter",
            ].map(descriptor => `Object.defineProperty(o, k, { ${descriptor} })`),
            "Object.setPrototypeOf(o, base)", "o.own = 1; $vm.toCacheableDictionary(o)", "o.own = 1; $vm.toUncacheableDictionary(o)",
            "o[k] = 1; Object.preventExtensions(o)", "o[k] = 1; Object.seal(o)", "o[k] = 1; delete o[k]",
        ]);
        const body = `
            ${pick(["", '"use strict";'])}
            const o = ${pick(["{ tag: 1 }", "{ tag: 1 }", "new C", "{ }", "opaque({ tag: 1 })", "[1, 2]", "Object.create(null)"])};
            let r = "";
            prepare(o, ${key}, i);
            try {
                ${pick(["", "r = o.tag;"])}
                ${definition()}
                ${random(3) ? "" : definition()}
                r += typeof o[${key}];
            } catch (e) { r = e.name; }`;
        return `
            class C { tag = 1 }
            const base = { set x(v) { this.called = 1; } };
            function prepare(o, k, i) {
                try {
                    if (i > ${pick([0, 500, 3000])} && !(i % ${pick([2, 7, 101])})) { ${prepare()} } else { ${random(2) ? "" : prepare()} }
                } catch { }
            }
            noInline(prepare); noDFG(prepare);
            function hot(i, t) { ${body} ${noteTier} return r + show(o); }
            function cold(i) { ${body} return r + show(o); }
            noInline(hot); noInline(cold); noDFG(cold);
            return (i, t) => { const a = hot(i, t), b = cold(i); if (a !== b) fail(i, a, "<>", b); };`;
    },

    // No definition is lost, and none gets past a property or an object that has been closed.
    defineRace() {
        const close = pick([
            "Object.freeze(o)", "Object.defineProperty(o, 'x', { value: -1, writable: false, configurable: false })",
            "Object.defineProperty(o, 'x', { get: getter, configurable: false })", "Object.seal(o)",
        ]);
        const make = pick(["{ tag: 1 }", "{ tag: 1, x: 0 }", "new C"]);
        const value = pick(["i", "i + 0.5", "{ i }"]);
        const target = random(2) ? `box.o = ${make}` : "box.o";
        const definer = n => `(i, t) => {
            const o = ${target}, v = ${value};
            if (o.tag !== 1) fail("tag");
            ${noteTier}
            try {
                Object.defineProperty(o, "k${n}", { value: v, ${ordinary} });
                if (o.k${n} !== v) fail("own");
                Object.defineProperty(o, "x", { value: v, ${ordinary} });
                if (opaque(o).k${n} !== v) fail("lost");
                if (o.x === undefined) fail("absent");
            } catch (e) {
                if (!(e instanceof TypeError)) throw e;
                if (Object.isExtensible(o) && Object.getOwnPropertyDescriptor(o, "x")?.configurable !== false) fail("refused", e);
            }
        }`;
        return `
            class C { tag = 1 }
            const box = { o: ${make} };
            let last, was, had;
            const hots = [${[1, 2, 3].map(definer)}];
            hots.forEach(f => noInline(f));
            return (i, t) => {
                if (t) return hots[t - 1](i, t);
                const o = box.o;
                if (last && (last.x !== was || Object.hasOwn(last, "x") !== had || Object.getOwnPropertyDescriptor(last, "x")?.configurable))
                    fail("changed", was, show(last));
                if (i > ${pick([0, 20000])} && !(i % ${pick([3, 50, 1000])})) {
                    ${close};
                    last = o; was = o.x; had = Object.hasOwn(o, "x");
                } else if (${random(2)}) { o.more = i; delete o.more; }
                box.o = ${make};
            };`;
    },

    // Between two synchronizations a thread has its own lastIndex.
    regExp() {
        const re = `/${pick(["a(b)?", "[ab ]", "(?<n>\\w+) ?", "x*(a|b| )", "[^c]{1,3}"])}/${pick(["g", "y", "gy", "gd", "gu", "yi"])}`;
        const matches = `
            let r = "";
            re.lastIndex = from;
            for (let n = 0, m; n < 6 && (m = re.${pick(["exec", "exec", "exec", "test"])}(s)); ++n) {
                r += m[0] + "," + m[1] + m.index + ${pick(["re.lastIndex", "typeof re.lastIndex", "RegExp.lastMatch", "m.groups?.n"])};
                ${pick(["", "", "re.lastIndex++;", "opaque(re);", "plain.exec(s);", "others.forEach(o => o.test('aa'));"])}
            }
            r += re.lastIndex;`;
        return `
            const re = ${re}, plain = /b/, others = Array.from({ length: ${pick([2, 40])} }, () => /a/g),
                subjects = ["ab a abb", "bab", "", "a\\u{1f600}ab b", "xxa ba".repeat(${pick([3, 3, 3000])}), " a b a b a b a b a b c".slice(1), "c", "aaaaaaa"],
                froms = [0, 1, 2, ${pick(["3", "100", '"1"', "-1", "{ valueOf: () => 1 }"])}];
            const expected = subjects.map(s => froms.map(from => { const re = ${re}; ${matches} return r; })), sync = words(1);
            return (i, t) => {
                const k = i + t * 3 & 7, s = subjects[k], from = froms[i >> 3 & 3];
                ${matches}
                ${noteTier}
                if (r !== expected[k][i >> 3 & 3]) fail(k, i >> 3 & 3, r, "<>", expected[k][i >> 3 & 3]);
                ${pick(["", "Atomics.load(sync, 0);", "if (!t) s.replace(re, '');"])}
            };`;
    },

    // A read of a property of globalThis gives a value that it has had during the read. `at` counts the steps begun and the steps ended.
    global() {
        const name = "name" + round;
        const target = random(3) ? "createGlobalObject().globalThis" : "globalThis";
        const steps = [];
        const values = [undefined];
        let own, inherited, isPermanent = false;
        function step(source) {
            steps.push(`() => { ${source} }`);
            values.push(own ? own.value : inherited);
        }
        function assign(value) {
            own = { value };
            step(`g.${name} = ${value}`);
        }
        function declare(how, value) {
            if (!own) {
                own = { value: undefined };
                isPermanent = how === "loadString";
            }
            step(`g.${how}("var ${name}")`);
            assign(value);
        }
        for (let value = 1; value < 7; ++value) {
            pick([
                () => step(`Object.defineProperty(Object.getPrototypeOf(g), "other${name}", { value: 1, configurable: true })`),
                () => { inherited = value; step(`g.Object.prototype.${name} = ${value}`); },
                () => { inherited = undefined; step(`delete g.Object.prototype.${name}`); },
                () => { own = isPermanent ? own : undefined; step(`delete g.${name}`); },
                () => assign(value),
                () => declare("eval", value),
                () => declare("loadString", value),
                () => step(`g.loadString("var other${value}${name}")`),
                () => step(`g.more${name} = 1, delete g.more${name}`),
            ])();
        }
        return `
            const g = ${target}, at = words(2), values = [${values.map(String)}], steps = [${steps}];
            let next = preciseTime() + 0.03;
            const hot = (h, t) => {
                const from = Atomics.load(at, 1), v = ${pick([`g.${name}`, `h.${name}`, `h[opaque("${name}")]`])}, to = Atomics.load(at, 0);
                ${noteTier}
                for (let k = from; k <= to; ++k) if (values[k] === v) return;
                fail(v, from, to);
            };
            noInline(hot);
            return (i, t) => {
                hot(g, t);
                if (!t && !(i & 63) && at[0] < steps.length && preciseTime() > next) {
                    steps[Atomics.add(at, 0, 1)]();
                    Atomics.add(at, 1, 1);
                    next = preciseTime() + 0.012;
                }
            };`;
    },

    // A native call gives its result, and what is live across it stays intact.
    ffi() {
        const isWrong = () => pick([
            "addI(i, t) !== (i + t | 0)",
            "addF((i & 255) + (i & 1) / 2, t) !== (i & 255) + (i & 1) / 2 + t",
            "addL(1n << 40n, i) !== (1n << 40n) + BigInt(i)",
            "sum(i, 1, 2, 3, 4, 5, 6, 7, t) !== i + t + 28",
            "ptr(i & 1 ? 2 ** 40 + i : null) !== (i & 1 ? 2 ** 40 + i : null)",
            "!ptr(i % 3001 ? 8 : new Uint8Array(8))",
            "back(address, t) !== t || mine[t].list.at(-1) !== mine[t].n",
        ]);
        return `
            const bind = (name, args, returns) => $vm.ffiFunction({ args, returns }, $vm.ffiFixture(name), name),
                addI = bind("ffi_add_i32", ["i32", "i32"], "i32"),
                addF = bind("ffi_add_f32", ["f32", "f32"], "f32"),
                addL = bind("ffi_add_i64", ["i64", "i64"], "i64"),
                sum = bind("ffi_sum_i32_9", Array(9).fill("i32"), "i64_fast"),
                ptr = bind("ffi_echo_ptr", ["ptr"], "ptr"),
                back = bind("ffi_call_cb_i32", ["function", "i32"], "i32");
            const mine = [0, 1, 2, 3].map(() => ({ n: 0, list: [0] })),
                callback = $vm.ffiCallback({ args: ["i32"], returns: "i32" }, t => {
                    const m = mine[t];
                    if (m.list.length > 200) m.list = [];
                    m.list.push(++m.n);
                    return t;
                }),
                address = callback.ptr, shared = [{ id: 1 }], base = { f: 1 }, heir = Object.create(base);
            return (i, t) => {
                const young = [i + 0.5, { i }], a = shared[0], f = heir.f;
                if (${isWrong()} || ${isWrong()}) fail("result", i);
                ${noteTier}
                if (young[0] !== i + 0.5 || opaque(young)[1].i !== i || a.id !== 1 || shared[0].id !== 1 || heir.f < f || !callback) fail("kept");
                if (!t) {
                    shared[0] = { id: 1 };
                    shared.length > 300 ? shared.length = 1 : shared.push(i);
                    if (i % 5000 == 4999) base.f++;
                }
            };`;
    },

    // Each thread keeps its own async context.
    context() {
        const between = [
            "", "if (!(i & 255)) Atomics.wait(w, 0, 0, 0.01);", "lock.hold(() => { if (load().t !== t) fail('held'); });",
            "if (!(i & 1023)) new Thread(() => store({ t: 9 })).join();", "opaque(new Array(50).fill(i));",
        ];
        return `
            const load = $vm.createBuiltin('(function () { "use strict"; return @getInternalField(@asyncContext, 0); })'),
                store = $vm.createBuiltin('(function (v) { "use strict"; @putInternalField(@asyncContext, 0, v); })'),
                w = words(1), lock = new Lock;
            return (i, t) => {
                if (i && (load().t !== t || load().i !== i - 1)) fail("kept");
                ${pick(["store", "$vm.setAsyncContext"])}({ t, i });
                ${pick(between)}
                ${noteTier}
                if (${pick(["load", "$vm.asyncContext"])}().t !== t || load().i !== i) fail("own");
            };`;
    },

    // One writer adds rising keys, and later deletes all but the multiples of `stride`.
    // An iteration sees those, in order, and no key that was gone when it began.
    map() {
        const isMap = random(2);
        const window = pick([1, 5, 40, 300]);
        const stride = pick([7, 64, 500]);
        const see = `{
            ${isMap ? "if (v.k !== k) fail('value', k);" : ""}
            if (!(k > last)) fail("order", last, k);
            last = k;
            if (k % ${stride}) { if (k < added - ${window}) fail("deleted", k, added); }
            else if (k !== kept++ * ${stride}) fail("skipped", k, kept);
        }`;
        const loop = pick(isMap ? [
            `for (const [k, v] of m) ${see}`,
            `m.forEach((v, k) => ${see});`,
            `for (const v of m.values()) { const k = v.k; ${see} }`,
            `for (let it = m.entries(), e; !(e = it.next()).done;) { const [k, v] = e.value; ${see} }`,
        ] : [
            `for (const k of m) ${see}`,
            `m.forEach(k => ${see});`,
            `for (const k of [...m]) ${see}`,
            `for (let it = m.keys(), e; !(e = it.next()).done;) { const k = e.value; ${see} }`,
        ]);
        return `
            const make = () => ({ m: new ${isMap ? "Map" : "Set"}, added: 0, cleared: 0 }), box = { now: make() };
            const read = t => {
                const now = box.now, m = now.m, added = Atomics.load(now, "added");
                let last = -1, kept = 0;
                ${loop}
                ${noteTier}
                if (kept * ${stride} < added && !Atomics.load(now, "cleared")) fail("ended", kept, added);
            };
            noInline(read);
            return (i, t) => {
                if (t) return read(t);
                const now = box.now, m = now.m, k = now.added;
                ${isMap ? "m.set(k, { k })" : "m.add(k)"};
                if ((k - ${window}) % ${stride}) m.delete(k - ${window});
                Atomics.store(now, "added", k + 1);
                if (k > ${pick([30, 300, 3000])}) {
                    box.now = make();
                    if (${random(2)}) { Atomics.store(now, "cleared", 1); m.clear(); }
                }
            };`;
    },

    // Sorts and reversals keep the elements.
    sort() {
        const length = pick([2, 3, 8, 16, 17]);
        const [element, id] = pick([["k", "x"], ["k + 0.5", "x - 0.5"], ["({ k })", "x.k"]]);
        return `
            const make = () => Array.from({ length: ${length} }, (_, k) => ${element}), id = x => ${id}, box = { a: make() };
            return (i, t) => {
                const a = box.a, sign = t & 1 ? 1 : -1;
                a.sort((x, y) => sign * (id(x) - id(y)));
                ${noteTier}
                let bits = 0;
                for (const x of a.slice()) bits |= 1 << id(x);
                if (bits !== ${2 ** length - 1}) fail(bits);
                if (!t) {
                    ${pick(["", "a.reverse();", "a['p' + (i & 15)] = i;"])}
                    if (!(i & 63)) box.a = make();
                }
            };`;
    },
};

// Returns the highest tier that ran.
function race(source, collect) {
    const tier = words(4);
    const best = words(4);
    const step = new Function("T", `const tier = T; /* ${round} */ ${source}`)(tier);
    noInline(step);
    const until = preciseTime() + (globalThis.each ?? 0.2);
    let error;
    function run(t) {
        try {
            for (let i = 0, nextCollection = 0; !error; ++i) {
                step(i, t);
                if (tier[t] > best[t])
                    best[t] = tier[t];
                if (i & 31)
                    continue;
                const now = preciseTime();
                if (now > until)
                    break;
                if (collect && t === 3 && now > nextCollection) {
                    collect();
                    nextCollection = preciseTime() + 0.02;
                }
            }
        } catch (e) {
            error ??= e;
        }
    }
    const threads = [1, 2, 3].map(t => new Thread(() => run(t)));
    run(0);
    threads.forEach(thread => thread.join());
    if (error) {
        print(`round ${round}: ${error}\n${source}`);
        throw error;
    }
    return Math.max(...best);
}

const name = globalThis.kind ?? Object.keys(kinds)[seed % Object.keys(kinds).length];
printErr(`kind ${name}`);
new Thread(() => { }).join();

const tiers = [];
for (const end = preciseTime() + seconds; preciseTime() < end && round <= (globalThis.only ?? round); ++round) {
    const source = kinds[name]();
    const collect = pick([null, null, edenGC, fullGC]);
    if (round !== (globalThis.only ?? round))
        continue;
    if (globalThis.verbose)
        printErr(`round ${round}\n${source}`);
    tiers.push(race(source, collect));
}
print("done", ...[0, 1, 2].map(lowest => tiers.filter(tier => tier >= lowest).length));
