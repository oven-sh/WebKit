// Four threads each warm a function on objects that then die, sleep while it compiles and collections run, and call it on new objects.
// So collections find compilations that refer to dead cells and have not been installed yet.
//
// Run it with the loop at the top of compile-race-fuzzer.js, but with -e "seed = $seed; seconds = 3".
// `slow` multiplies the sleeps: with ASan, set "slow = 5; seconds = 6".
//
// The last line counts the functions, and those that ran optimized.

// An object with a prototype and structures of its own, for which each of `uses` gives v.
function makeObject(v) {
    const proto = {
        v,
        inner: { v },
        get g() { return v; },
        set s(x) { this.own = x; },
        m() { return v; },
        list: [v],
        map: new Map([[1, v]]),
        typed: Int32Array.of(v),
        text: "t" + v + "!".repeat(v & 7),
        key: Symbol(),
        re: new RegExp("a|" + v),
    };
    proto.C = class {
        #p = v;
        constructor() { this.a = v; }
        p() { return this.#p; }
    };
    proto.bound = proto.m.bind(proto);
    proto[proto.key] = v;
    proto.fresh = new Function(`return ${v}`);
    proto.proxy = new Proxy({ v }, { get: target => target.v });
    const o = Object.create(proto);
    o["n" + v] = 1;
    o.own = v;
    return o;
}
noInline(makeObject);

const uses = [
    "o.v", "o.inner.v", "o.g", "(o.s = v, o.own)", "o.m()", "o.list[0]", "o.map.get(1)", "o.typed[0]", "o.text.length && v", "o[o.key]",
    "o.re.test('a') && v", "new o.C().a", "(keep[0] = new o.C).p()", "new o.C instanceof o.C && v", "o.bound()", "o.fresh()", "o.proxy.v",
    "(x = Object.create(o), x.b = v, x.c = 1, keep[0] = x).b", "({ ...o }).own", "Object.keys(o).length === 2 && v", "o.missing ?? v",
    "(x = Object.create(o), x.b = 1, delete x.b, x.v)", "'inner' in o && v", "Object.getPrototypeOf(o).v",
];

function callOnNewObjects(f, v, calls, iterations, isPolymorphic) {
    const first = makeObject(v);
    const second = isPolymorphic ? makeObject(v) : first;
    const keep = [0];
    let wasOptimized;
    for (let i = 0; i < calls; ++i)
        wasOptimized = f(i & 1 ? first : second, v, iterations, keep);
    return wasOptimized;
}
noInline(callOnNewObjects);
noDFG(callOnNewObjects);

const neverNotified = new Int32Array(new SharedArrayBuffer(4));
const sleep = milliseconds => Atomics.wait(neverNotified, 0, 0, milliseconds * (globalThis.slow ?? 1));
const latestFunctions = [];
const end = preciseTime() + seconds;

function run(t) {
    let state = (seed * 4 + t) * 2654435761 >>> 0 || 1;
    function random(limit) {
        state ^= state << 13;
        state ^= state >>> 17;
        state ^= state << 5;
        return (state >>> 0) % limit;
    }
    const pick = list => list[random(list.length)];
    const check = use => `if ((${use}) !== v) throw new Error("WRONG ${use}");`;
    const checks = () => Array.from({ length: 1 + random(3) }, () => check(pick(uses))).join(" ");
    const loop = () => `for (let i = 0; i < n; ++i) { ${checks()} }`;
    const bodies = [checks, loop, () => loop() + loop(), () => `for (let j = 0; j < 3; ++j) { ${checks()} ${loop()} }`];

    let functions = 0;
    let optimized = 0;
    for (; preciseTime() < end; ++functions) {
        let f = random(3) ? null : latestFunctions[random(4)];
        if (!f) {
            f = new Function("o", "v", "n", "keep", `let x; /* ${t} ${functions} */ ${pick(bodies)()} return $vm.dfgTrue();`);
            noInline(f);
            latestFunctions[t] = f;
        }
        const iterations = pick([1, 5, 300]);
        let wasOptimized = false;
        for (let i = 2 + random(5); i--;) {
            const v = 1 + random(1e6);
            const calls = 1 + random(pick([30, 300, 3000]) / (iterations > 5 ? 30 : 1));
            wasOptimized |= callOnNewObjects(f, v, calls, iterations, !random(5));
            sleep(pick([0, 1, 4, 12]));
            if (!random(4))
                pick([edenGC, fullGC])();
        }
        optimized += wasOptimized;
    }
    return [functions, optimized];
}

const threads = [1, 2, 3].map(t => new Thread(() => run(t)));
const collector = new Thread(() => {
    for (let i = 0; preciseTime() < end; ++i) {
        sleep(5);
        (i & 1 ? fullGC : edenGC)();
    }
});
const counts = [run(0), ...threads.map(thread => thread.join())];
collector.join();
print("done", ...[0, 1].map(column => counts.reduce((sum, row) => sum + row[column], 0)));
