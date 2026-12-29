//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// Optimized code takes a descriptor that is a literal apart. That has to end as a call of the function does.
const call = new Proxy(Object.defineProperty, { }), getter = () => 1;
const field = "value: v, writable: true, enumerable: true, configurable: true";
const preparations = [
    o => o,
    o => o.x = 0,
    o => Object.preventExtensions(o),
    o => Object.seal(Object.assign(o, { x: 0 })),
    o => call(o, "x", { value: 0 }),
    o => call(o, "x", { value: 0, configurable: true }),
    o => call(o, "x", { set() { throw new Error("called"); }, configurable: true }),
    o => Object.setPrototypeOf(o, Object.freeze({ x: 0 })),
    o => new Thread(() => Thread.restrict(o)).join(),
];
const prepare = (o, index) => preparations[index](o);
noInline(prepare);
function compile(literal, define = Object.defineProperty) {
    const site = new Function("prepare", "define", `return (index, v, tier) => {
        const o = { };
        prepare(o, index);
        tier[0] = currentTier();
        define(o, "x", { ${literal} });
        tier[0] = currentTier();
        return o;
    }`)(prepare, define);
    noInline(site);
    return site;
}
function outcome(site, index) {
    const tier = new Int32Array(1);
    try {
        return { text: Object.entries(Object.getOwnPropertyDescriptor(site(index, getter, tier), "x")).join(), tier: tier[0] };
    } catch (error) {
        return { text: String(error), tier: error.stack.includes("defineProperty@") ? Math.min(tier[0], 1) : tier[0] };
    }
}
function warm(site) {
    const tier = new Int32Array(1);
    let turn = 0;
    shouldReachTier(site, () => (site(turn++ & 1, getter, tier), tier[0]));
}

for (const literal of [field, "value: v", "get: v, enumerable: true", "get() { }, set() { }", "value: 1, enumerable: v"]) {
    inParallel(2, thread => {
        // A thread could optimize a function that the other has warmed before it has a profile of the call.
        const site = compile(`${literal} /* ${thread} */`), reference = compile(literal, call);
        for (let i = 0; i < 4 * preparations.length; ++i) {
            const index = i % preparations.length;
            shouldReachTier(`${literal} after ${preparations[index]}`, () => {
                warm(site);
                const { text, tier } = outcome(site, index);
                shouldBe(text, outcome(reference, index).text);
                return tier;
            }, 10);
        }
    });
}

// A literal that is changed through another reference counts as it is then.
{
    const box = { }, byIndex = function (index) { arguments[index].value = 2; };
    for (const change of ["descriptor.value = 2", "box.descriptor = descriptor; alias.descriptor.value = 2", "byIndex(one, descriptor)", "[descriptor, descriptor][one].value = 2"]) {
        const site = new Function("box", "byIndex", `return (alias, one) => {
            const descriptor = { value: 1 };
            ${change};
            shouldBe(Object.defineProperty({ }, "x", descriptor).x, 2);
            return currentTier();
        }`)(box, byIndex);
        noInline(site);
        shouldReachTier(change, () => site(box, 1));
    }
}

// The FTL does not even allocate the literal.
if (requiredTier === 3) {
    const o = { }, site = () => (Object.defineProperty(o, "x", { value: 1, writable: true }), currentTier());
    noInline(site);
    shouldReachTier("a site with a constant object", site);
    const before = $vm.heapTotalBytesAllocated();
    let callsBelowFTL = 0;
    for (let i = 0; i < 20000; ++i)
        callsBelowFTL += site() < 3;
    assert($vm.heapTotalBytesAllocated() - before < 200000 + 64 * callsBelowFTL, "allocates descriptors");
}

// Neither a frozen property nor a descriptor that another thread changes is taken for what it was.
{
    const box = { object: { }, descriptor: { } };
    raceOptimized(2000, () => {
        const o = box.object = { };
        try {
            Object.defineProperty(o, "x", { value: 1, writable: true, enumerable: true, configurable: true });
        } catch (error) {
            assert(error instanceof TypeError);
        }
        const { value, enumerable } = Object.getOwnPropertyDescriptor(Object.defineProperty({ }, "x", box.descriptor = { value: false, enumerable: false }), "x");
        assert(enumerable || !value, "has read the descriptor in two steps");
        return currentTier() >= requiredTier;
    }, () => {
        const { object, descriptor } = box;
        descriptor.enumerable = true;
        descriptor.value = true;
        call(object, "x", { value: 2, writable: false, configurable: false });
        shouldBe(object.x, 2);
        return true;
    });
}

// A literal inherits what another thread has added to Object.prototype.
{
    const site = compile("value: 2");
    warm(site);
    new Thread(() => Object.prototype.enumerable = true).join();
    shouldBe(outcome(site, 0).text, "value,2,writable,false,enumerable,true,configurable,false");
}
