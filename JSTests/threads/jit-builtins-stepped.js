//@ skip unless $hostOS == "linux" and $architecture == "x86_64"
//@ slow!
//@ $skipModes.merge([:default, :no_jit_destroy_vm, :small_heap, :collect_continuously]) # They have no JIT code to step through.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--validateDFGClobberize=1")
globalThis.hotRaceOptions = { places: 500, ...globalThis.hotRaceOptions };
load("./resources/hot-races.js", "caller relative");

// The lower tiers call C++ for all of these.
raceHotCode(requiredTier < 2 ? { } : {
    maps: {
        subjects: ["new Map([[1, 1], [2, 2]])"],
        reads: lines`
            x.get(1)
            x.size
            (() => { for (const value of x.values()) return value; })()`,
        changes: lines`
            x.delete(1)
            x.clear()`,
    },
    atomics: {
        subjects: ["{ a: 1, b: 2 }"],
        reads: lines`
            Atomics.load(x, "a")
            Atomics.or(x, "a", 1)`,
        changes: lines`
            delete x.a; x.c = 4
            Object.defineProperty(x, "a", { get: () => 4 })
            Object.freeze(x)
            Atomics.add(x, "a", { valueOf: () => 2 })`,
    },
});
