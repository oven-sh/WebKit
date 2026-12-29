//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", *NO_CJIT_OPTIONS, *WARM_OPTIONS)
//@ run("dfg", "-e", "globalThis.requiredTier=2")
//@ run("ftl", "--useFTLJIT=1", "-e", "globalThis.requiredTier=3") if $isFTLPlatform
load("./resources/meetings.js", "caller relative");

const make = () => [{ object: { k: 1 } }];

// A definition does not exit because another thread has added a property to the object. A mistake shows at more than one place.
let exits = 0;
atEachNode("an addition", {
    make,
    use(box) {
        const o = box.object = { k: 1 };
        Object.defineProperty(o, "x", { value: o, writable: true });
        return currentTier() < requiredTier;
    },
    change: box => box.object.y = 1,
    check: (hasExited, box) => (exits += hasExited, box.object.x === box.object),
});
assert(exits <= 1, `${exits} exits`);

// A field that has become a store does not overwrite a frozen property.
atEachNode("a frozen property", {
    make,
    use(box) {
        const o = box.object = { k: 1 };
        Object.defineProperty(o, "x", { value: 1, writable: true, enumerable: true, configurable: true });
    },
    change: box => box.changed = Object.defineProperty(box.object, "x", { value: 2, writable: false, configurable: false }),
    check: (result, box) => (result === undefined || result instanceof TypeError) && box.changed.x === 2,
});
