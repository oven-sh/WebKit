//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateSharedAccesses=1")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// The validation of shared accesses accepts these.
function compile(source, makeValue)
{
    const compiled = new Function("x", "n", `${source}; return currentTier();`);
    noInline(compiled);
    let calls = 0;
    shouldReachTier(source, () => compiled(makeValue(calls++), 1));
}

compile("for (let i = 0; i < n; ++i) x.added = i", i => i & 1 ? { a: 1 } : { b: 1 });

// x is predicted to be an object, and proven to be an integer.
for (const expression of ["x & 5", "x | 4", "x ^ 4", "x << 1", "x >> 1", "x >>> 1", "~x", "Number(x)", "parseInt(x)"])
    compile(`x = x.value; if (typeof x === "number" && "ab".charCodeAt(x)) globalThis.sink = ${expression}`, i => ({ value: i & 1 ? Math.max : 1 }));

// A constant is tested right in front of a polymorphic access, and is no prototype.
class Root {
    constructor(count)
    {
        this.id = count;
        for (let i = 0; i < count; ++i)
            this["name" + i] = i;
    }
}
class Task extends Root {
    #state = null;
    size() { return 1; }
    static reset(task) { task.#state = idle; }
}
class LongTask extends Task {
    size() { return 2; }
}
const idle = { isIdle: true }, tasks = Array.from({ length: 20 }, (_, i) => new Task(i)), firstTask = tasks[2];
compile("let o = firstTask; for (let i = 0; i < 3; ++i) { n = n * 3 + o.size() ^ i * n; o = x; } globalThis.sink = n", i => i & 1 ? tasks[0] : new LongTask(1));
const resetAny = task => { Task.reset(task); };
noInline(resetAny);
for (let i = 0; i < 6000; ++i)
    resetAny(tasks[i < 3000 ? 0 : i % 20]);
compile("n = x.id; Task.reset(x)", i => tasks[i & 1]);

// The literal is made in two places, and its length is folded.
compile("const o = x.o, c = x.c, pair = [o, o]; if (!(c & 2)) { for (let i = 0; i < (c & 5); i++) o.x; globalThis.sink = pair[1]; n = pair.length; }", c => ({ o: { }, c }));

// Two fields are loaded in front of the loop behind one test, and again in it.
compile("for (let i = 0; i < n + 3; ++i) x.a[i] += x.b[i] * 2", () => ({ a: new Float64Array(4), b: new Float64Array(4) }));

// The element is read at a checkpoint, and the length in front of it.
Array.prototype[2] = "two";
compile("const [first] = x; globalThis.sink = first", () => new Array(5));
