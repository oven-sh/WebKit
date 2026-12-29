//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.

// Endless loops of random shapes. Each has to let another thread stop it. For more of them: -- <first seed> <count>
const [firstSeed, count] = globalThis.arguments?.map(Number) ?? [208, 32];
let seed;
const random = limit => ((seed = Math.imul(seed, 1103515245) + 12345 >>> 0) >>> 8) % limit;
const pick = (...choices) => choices[random(choices.length)];

const words = new Int32Array(2), isDone = 0, turns = 1;
class Counter {
    constructor(end) { this.value = 0; this.end = end; }
    [Symbol.iterator]() { return this; }
    next()
    {
        const value = this.value = words[turns] = this.value + 1 & 0xffffff;
        return { value, done: !!words[isDone] || value === this.end };
    }
}

// Gives the body of a function that returns `(end, wanted) => ...`. The loop counts `t` up to `end`.
function makeProgram()
{
    const kind = pick("function", "function", "function", "generator", "generator", "tail", "global", "inlined", "async");
    let loops = 0;
    const condition = () => pick("!(t & 63)", "!(t & 63)", "!(t & 15)", "!(t & 511)", "t === 50", "t === wanted");
    const anyCondition = () => pick(condition(), condition(), "t & 1", "t & 511");
    const maybeThrow = () => `if (${condition()}) ${kind === "tail" ? "s = t" : pick("throw t", "throw t", "raise(t)")};`;
    const block = (depth, labels, isInTry) => Array.from({ length: 1 + random(depth ? 2 : 3) }, () => statement(depth, labels, isInTry)).join(" ");
    function statement(depth, labels, isInTry)
    {
        const inner = steps => block(depth + steps, labels, isInTry);
        const forms = [() => "s = s + t | 0;", () => "s = s * 31 + t | 0;"];
        if (labels.length)
            forms.push(() => `if (${anyCondition()}) continue ${pick(...labels)};`);
        if (labels.length > 1)
            forms.push(() => `if (${anyCondition()}) break ${pick(...labels.slice(1))};`);
        if (isInTry)
            forms.push(maybeThrow);
        if (kind === "generator")
            forms.push(() => "if (t === wanted) yield t;", () => `if (${anyCondition()}) yield t;`);
        if (kind === "async")
            forms.push(() => "if (t === wanted) await t;");
        if (depth < 3) {
            const tryCatch = () => `try { ${maybeThrow()} ${block(depth + 1, labels, true)} } catch { ${pick("", labels.length ? `continue ${pick(...labels)};` : "", inner(2))} }`;
            forms.push(tryCatch, tryCatch,
                () => `try { ${inner(1)} } finally { ${inner(2)} }`,
                () => `if (${anyCondition()}) { ${inner(1)} }`,
                () => `switch (t & 3) { case 0: ${inner(2)} case 1: break; default: ${inner(2)} }`,
                () => "if (t === 50 && once) { once = false; for (let j = 0; j < 1e5; ++j) s = s * 31 + j | 0; }",
                () => {
                    const label = "loop" + ++loops;
                    return `${label}: for (let j = 0; j < ${pick(2, 3, 4, "(t & 7)")}; ++j) { s = s + j | 0; ${random(2) ? block(depth + 1, labels.length ? [...labels, label] : labels, isInTry) : ""} }`;
                });
        }
        return pick(...forms)();
    }

    const body = block(0, kind === "tail" ? [] : ["top"], false), turn = `t = words[turns] = t + 1 & 0xffffff; ${body}`, ends = "(words[isDone] || t === end)";
    const loop = "let t = 0, s = 0, i = 0, once = end < 0; top: " + pick(
        `while (!${ends}) { ${turn} }`,
        `do { ${turn} } while (!${ends});`,
        `for (;;) { if ${ends} break; ${turn} }`,
        `for (t of new Counter(end)) { ${body} }`,
        `for (t of new Counter(end)) { ${body} }`,
        `for (;;) { s = s + i | 0; if (++i < ${pick(2, 3, 4)}) continue; if ${ends} break; ${turn} i = 0; }`);
    const raise = "const raise = t => { throw t; };", f = `f(end, wanted) { ${loop} return s; }`, all = "(end, wanted, t, s, once)";
    return {
        function: `${raise} return function ${f};`,
        inlined: `${raise} function ${f} return (end, wanted) => f(end, wanted) + 1;`,
        generator: `${raise} function* ${f} return (end, wanted) => { for (const _ of f(end, wanted)) { } };`,
        async: `${raise} async function ${f} return (end, wanted) => { f(end, wanted); drainMicrotasks(); };`,
        tail: `"use strict"; function g${all} { return f${all}; } function f${all} { if ${ends} return s; ${turn} return ${pick("f", "g")}${all}; } return (end, wanted) => f(end, wanted, 0, 0, end < 0);`,
        global: `return end => end < 0 && loadString(${JSON.stringify(`{ ${raise} const end = -1, wanted = 4; ${loop} }`)});`,
    }[kind];
}

const stopOthers = () => new Uint8Array(8).buffer.transfer();
new Thread(stopOthers).join();
for (let index = firstSeed; index < firstSeed + count; ++index) {
    seed = Math.imul(index + 1, 2654435761);
    const source = makeProgram(), run = new Function(source)();
    if (globalThis.arguments)
        print(index, source);
    noInline(run);
    words[isDone] = 0;
    for (let calls = pick(0, 30, 300, 300); calls--;)
        run(100, 4);
    words[turns] = 0;
    const stopper = new Thread(() => {
        for (let stops = 0; stops < 3; ++stops) {
            for (const start = Atomics.load(words, turns); (Atomics.load(words, turns) - start & 0xffffff) < 20000;) { }
            stopOthers();
        }
        Atomics.store(words, isDone, 1);
    });
    run(-1, pick(-1, 4));
    stopper.join();
}
