//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// An embedder can make the prototype property of a built-in constructor permanent, so that it gets an allocation profile. That has to follow each change.
let id = 0;
function makeConstructor()
{
    const Made = $vm.createBuiltin(`(function () { "use strict"; return function Made${++id}() { this.x = 1; }; })`)();
    Made.prototype = { };
    Object.defineProperty(Made, "prototype", { configurable: false });
    return Made;
}

function optimizedCreatorOf(Made)
{
    const create = new Function("Made", `return () => [new Made, currentTier()]; // ${id}`)(Made);
    noInline(create);
    shouldReachTier("new", () => create()[1]);
    return () => create()[0];
}

class Returns { constructor(object) { return object; } }
for (const [change, replaces] of [
    [(Made, other) => { Made.prototype = other; }, true],
    [(Made, other) => Object.defineProperty(Made, "prototype", { value: other }), true],
    [(Made, other) => Object.assign(Made, { prototype: other }), true],
    [(Made, other) => Reflect.set({ }, "prototype", other, Made), true],
    [(Made, other) => { new Proxy(Made, { }).prototype = other; }, true],
    [(Made, other) => Atomics.store(Made, "prototype", other), true],
    [(Made, other) => Atomics.compareExchange(Made, "prototype", Made.prototype, other), true],
    [Made => delete Made.prototype, false],
    [(Made, other) => Reflect.defineProperty(Made, "prototype", { get: () => other }), false],
    [(Made, other) => shouldThrow(() => new class extends Returns { prototype = other; }(Made), TypeError), false],
    ...[other => other, () => undefined].map(revive => [(Made, other) => JSON.parse("[0, 0]", function (key, value) {
        if (key === "0")
            this[1] = Made;
        return key === "prototype" ? revive(other) : value;
    }), false]),
]) {
    const Made = makeConstructor(), first = Made.prototype, other = { }, create = optimizedCreatorOf(Made);
    new Thread(() => change(Made, other)).join();
    assert(Made.prototype === (replaces ? other : first), `the property behind ${change}`);
    assert(Object.getPrototypeOf(create()) === Made.prototype, `a new object behind ${change}`);
}

// The profile is filled again while the next prototype is stored.
const Made = makeConstructor(), create = optimizedCreatorOf(Made), state = { isDone: false };
inParallel(3, thread => {
    while (thread && !Atomics.load(state, "isDone"))
        shouldBe(create().x, 1);
    try {
        for (let i = 0; !thread && i < 2000; ++i) {
            const prototype = Made.prototype = { };
            assert(Object.getPrototypeOf(create()) === prototype, "an old prototype");
        }
    } finally {
        Atomics.store(state, "isDone", true);
    }
});
