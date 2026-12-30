// Has the concurrent JIT compile readers of a constant object while three Threads write that object.
// It finds crashes and failed assertions. What a racing read returns is not checked, and a seed fixes the programs but not the timing.
//
// Set `seed` and `seconds` with -e. `kind` is a key of `kinds`, and is chosen by the seed if it is not set.
//
// With a release build of b278f14c1a on x86-64, three of these bash loops side by side crashed in 23 of 155 runs,
// and in 0 of 144 with --useConcurrentJIT=0. On an overloaded machine only about one run in twenty crashed.
//
//   for ((end = SECONDS + 150; SECONDS < end;)); do
//       seed=$((SRANDOM % 1000000)) warm=400 long=1000 more=
//       ((seed & 16)) || warm=20 long=20
//       ((seed & 32)) || more="--contendedWritesToStripeMap=1 --pauseFactorAfterSettlingMap=0"
//       ((seed & 192)) || more="$more --collectContinuously=1"
//       timeout -s KILL 90 jsc --useJSThreads=1 --useJSThreadsJIT=1 --useConcurrentJIT=1 --useDollarVM=1 --scribbleFreeCells=1 \
//           --validateDoesGC=0 --numberOfGCMarkers=2 --repatchBufferingCountdown=0 --thresholdForJIT{AfterWarmUp,Soon}=10 \
//           --thresholdFor{,FTL}Optimize{AfterWarmUp,Soon}=$warm --thresholdForOptimizeAfterLongWarmUp=$long $more \
//           -e "seed = $seed; seconds = 3; kind = seed & 1 ? 'map' : 'set'" compile-race-fuzzer.js || echo "FAILED $? seed $seed"
//   done

let state = seed * 2654435761 >>> 0 || 1;
function random(limit) {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) % limit;
}
const pick = list => list[random(list.length)];

// How to make it, writes, reads.
const kinds = {
    map: ["new Map", "o.set(i & 1023, { i }); o.delete(i * 7 & 1023); o.set('k' + (i & 63), i)", "o.get(i & 1023); o.has(1); o.size; o.keys().next()"],
    set: ["new Set", "o.add(i & 1023); o.delete(i * 7 & 1023)", "o.has(i & 1023); o.size; o.values().next()"],
    weak: ["new WeakMap", "o.set(keys[i & 63], { i }); o.delete(keys[i * 7 & 63])", "o.get(keys[1]); o.has(keys[i & 63])"],
    array: ["[1, 2, 3]", "o.length < 500 ? o.push(i) : o.length = 2; o.pop(); o.shift(); o[i & 15] = i + 0.5; o[i & 15] = { i }; o.reverse(); o[100000 + (i & 7)] = i", "o[0]; o[i & 7]; o.length; o.indexOf(2); 1 in o; o.at(-1)"],
    object: ["{ a: 1, b: 2 }", "o.a = { i }; o['p' + (i & 127)] = i; delete o['p' + (i * 7 & 127)]; o[i & 15] = i; Atomics.add(o, 'b', 1)", "o.a; o.b; o.p3; o[1]; Object.keys(o); ({ ...o })"],
    regExp: ["/a(b)?/g", "o.test('xabab'); o.lastIndex = i & 3; 'abab'.replace(o, 'c'); i & 255 || o.compile(i & 256 ? 'b' : 'a', 'g')", "o.test('ab'); o.exec('xab'); o.lastIndex; 'ab'.replace(o, ''); 'ab'.search(o); o.flags"],
    date: ["new Date(0)", "o.setTime(i * 1e7); o.setHours(i & 15); o.getDay()", "o.getTime(); o.getFullYear(); o.getUTCDate()"],
    typed: ["new Int32Array(64)", "o[i & 63] = i; o.buffer; Atomics.add(o, 1, 1); i % 3000 || o.buffer.transfer()", "o[1]; o[i & 63]; o.length; o.byteOffset"],
    resizable: ["new Int32Array(new ArrayBuffer(64, { maxByteLength: 8192 }))", "o[i & 63] = i; i & 255 || o.buffer.resize(i & 8188)", "o[1]; o[i & 63]; o.length"],
    func: ["function (x) { return x; }", "o.prototype = { i }; new o; o.name; o.bind(null, i)(); delete o.length", "o(1); new o; keys[0] instanceof o; o.prototype; o.name; o.length; o.bind(1); o.toString()"],
    bound: ["function (x) { return x; }.bind(null, 1)", "o.name; o.length; new o; o(i)", "o(1); new o; o.name; o.length"],
    error: ["new Error('e')", "o.stack; o.stack = 's' + i; delete o.line; o.message = i", "o.stack; o.message; o.line"],
    args: ["(function (x) { return arguments; })(1, 2, 3)", "o[i & 3] = i; delete o[i & 3]; o.length = i & 3", "o[0]; o.length; Math.max.apply(null, o)"],
    proxy: ["new Proxy({ a: 1 }, { })", "o.a = i; delete o.b; o.b = i", "o.a; 'b' in o"],
    generator: ["(function* () { for (let i = 0;;) yield ++i; })()", "o.next()", "o.next().value"],
    rope: ["{ }", "s.charCodeAt(i & 31); keys[s]; s.slice(3, 30)", "s.length; s[3]; s + 'x'; s === 'a'; keys[s]; s.indexOf('b')"],
};
const anyWrites = "o.more = i; delete o.more; o['n' + (i & 31)] = i; i % 2000 || Object.freeze(o); i & 255 || Object.defineProperty(o, 'g', i & 256 ? { get() { }, configurable: true } : { value: 1, configurable: true })".split("; ");
const anyReads = "o.more; o.g; heir.more; 'tag' in o; o instanceof Object; Object.getPrototypeOf(o); typeof o; o.missing; Object.prototype.toString.call(o)".split("; ");

const name = globalThis.kind ?? Object.keys(kinds)[seed % Object.keys(kinds).length];
const [make, writes, reads] = kinds[name].map((text, i) => i ? text.split("; ") : text);
const keys = Array.from({ length: 64 }, () => ({ }));
const statements = generate => Array.from({ length: 1 + random(3) }, (_, i) => generate(i)).join(" ");
const guarded = expression => `try { r = ${expression}; } catch (e) { if (!(e instanceof TypeError)) throw e; }`;
const box = { job: () => { } };
const stop = new Int32Array(new SharedArrayBuffer(4));

printErr(`kind ${name}`);
const threads = [0, 1, 2].map(() => new Thread(() => {
    for (let i = 1; !Atomics.load(stop, 0); i += 64)
        box.job(i);
}));

let functions = 0;
let optimized = 0;
try {
    for (const end = preciseTime() + seconds; preciseTime() < end;) {
        const o = new Function(`return ${make} // ${functions}`)();
        const s = "a".repeat(20) + functions + "b".repeat(20);
        o.tag = keys[0];
        const heir = random(3) ? o : Object.create(o);
        // Each source is new and runs once, so its variables are constants to the compiler.
        const closed = body => new Function("O", "H", "T", "keys", `const o = O, heir = H, s = T; /* ${++functions} */ return ${body}`)(o, heir, s, keys);

        box.job = closed(`from => {
            let r;
            for (let i = from; i < from + 64; ++i) { ${statements(() => guarded(pick(random(6) ? writes : anyWrites)))} }
            return r;
        }`);

        for (let n = 1 + random(12); n--;) {
            const hot = closed(`(i, out) => {
                let r;
                ${statements(k => guarded(pick(random(3) ? reads : anyReads)) + `out[${k}] = r;`)}
                out[3] = [i, { i }];
                if (o.tag !== keys[0] || heir.tag !== keys[0])
                    throw new Error("tag");
                return $vm.dfgTrue();
            }`);
            noInline(hot);
            const out = [];
            let inTier = 0;
            for (let i = 0, until = preciseTime() + 0.05; inTier < 1500 && (i & 63 || preciseTime() < until); ++i) {
                inTier += hot(i, out);
                if (out[3][0] !== i || out[3][1].i !== i)
                    throw new Error("a private object has changed");
            }
            optimized += !!inTier;
        }
    }
} finally {
    Atomics.store(stop, 0, 1);
    threads.forEach(thread => thread.join());
}
print(`done: ${functions} functions, ${optimized} readers optimized`);
