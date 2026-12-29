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
