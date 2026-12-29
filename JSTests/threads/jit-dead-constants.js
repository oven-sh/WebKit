//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Optimized code does not keep a prototype alive, whichever thread collects. Its callers go on in other code.
function compileOnPrototypes(count) {
    return Array.from({ length: count }, () => {
        const read = new Function("object", `assert(object.value === 1); return currentTier(); // ${Math.random()}`);
        const call = new Function("read", `return object => read(object) // ${Math.random()}`)(read);
        noInline(read);
        noInline(call);
        const prototype = { value: 1 };
        shouldReachTier("the read", () => call(Object.create(prototype)));
        return { call, reference: new WeakRef(prototype) };
    });
}

function test(collect) {
    const cases = compileOnPrototypes(20);
    releaseWeakRefs();
    collect();
    // A compilation that is still under way, or a stale word of a stack, can keep a few.
    assert(cases.filter(({ reference }) => reference.deref()).length < cases.length / 2);
    for (const { call } of cases)
        shouldReachTier("the read, again", () => call({ value: 1 }));
}

for (const collect of [fullGC, () => new Thread(fullGC).join()]) {
    test(collect);
    inParallel(3, () => test(collect));
}
