//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// What the built-in modules of an embedder do. Their constructors get a prototype property by a store, so it is configurable.
function makeConstructor(prototype) {
    const Made = $vm.createBuiltin(`(function () {
        "use strict";
        return function Made(x) { this.a = this.b = this.c = this.d = this.e = this.f = this.g = this.h = x; };
    })`)();
    Made.prototype = prototype;
    assert(Object.getOwnPropertyDescriptor(Made, "prototype").configurable);
    return Made;
}

// Their objects have room for their properties.
{
    const Made = makeConstructor({});
    runOptimized(i => {
        const optimized = currentTier() >= requiredTier;
        assert($vm.inlineCapacity(new Made(i)) >= 8);
        return optimized;
    });
}

// Each gives the prototype of the objects that are made afterwards.
const changes = [
    Made => Made.prototype = {},
    Made => Object.defineProperty(Made, "prototype", { value: {} }).prototype,
    Made => Object.assign(Made, { prototype: {} }).prototype,
    Made => (Made.prototype = 1, Object.prototype),
    Made => (delete Made.prototype, Object.prototype),
    (Made, prototype = {}) => Object.defineProperty(Made, "prototype", { get: () => prototype }).prototype,
];

for (const [index, change] of changes.entries()) {
    const expected = { prototype: {} };
    const Made = makeConstructor(expected.prototype);
    const step = new Function("Made", "expected", `return () => {
        const optimized = currentTier() >= requiredTier;
        assert(Object.getPrototypeOf(new Made(${index})) === expected.prototype, "change ${index}");
        return optimized;
    }`)(Made, expected);
    runOptimized(step);
    expected.prototype = new Thread(change, Made).join();
    runOptimized(step);
}

// A thread that fills the profile during a change neither leaves the old prototype there nor calls a getter where it must not throw.
{
    const Made = makeConstructor({});
    const thrown = new Error;
    const construct = () => {
        try {
            return Object.getPrototypeOf(new Made(0));
        } catch (error) {
            return error;
        }
    };
    const all = [...changes, () => (Object.defineProperty(Made, "prototype", { get() { throw thrown; } }), thrown)];
    const race = { stop: false };
    inParallel(3, thread => {
        while (thread && !Atomics.load(race, "stop"))
            construct();
        try {
            for (let i = 0; !thread && i < testLoopCount; ++i) {
                Object.defineProperty(Made, "prototype", { value: {}, writable: true, configurable: true });
                assert(all[i % all.length](Made) === construct());
            }
        } finally {
            Atomics.store(race, "stop", true);
        }
    });
}

// Each thread finds its own async context, in code that they share.
{
    const load = $vm.createBuiltin(`(function () { "use strict"; return @getInternalField(@asyncContext, 0); })`);
    const store = $vm.createBuiltin(`(function (value) { "use strict"; @putInternalField(@asyncContext, 0, value); })`);
    runOptimized((i, thread) => {
        const optimized = currentTier() >= requiredTier;
        const context = { thread };
        store(context);
        assert($vm.asyncContext() === context);
        $vm.setAsyncContext(i);
        shouldBe(load(), i);
        return optimized;
    });
    store(undefined);
}
