//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/freezing.js", "caller relative");

// Without a race, Object.freeze() and Object.seal() do what they do without threads, and no more. That another thread exists changes nothing.
const end = new Latch;
const bystander = started(() => end.wait());

const refused = (proxy, action = "freeze") => `var array = [1, 2, 3]; Object.create(array); try { Object.${action}(${proxy}); } catch { }`;
const holes = array => `const array = ${array}; delete array[0]; Object.create(array); Object.freeze(new Proxy(array, { }));`;
const harmless = {
    "a prototype without elements, twice": `Object.freeze(Array.prototype); Object.freeze(Array.prototype);`,
    "seal, then freeze": `Object.seal(Array.prototype); Object.freeze(Array.prototype);`,
    "preventExtensions, then seal": `Object.preventExtensions(Array.prototype); Object.seal(Array.prototype);`,
    "an empty array as a prototype": `function List() { } List.prototype = []; new List; Object.freeze(List.prototype); Object.freeze(List.prototype);`,
    "an emptied array, three times": `const array = [1]; array.pop(); Object.freeze(array); Object.freeze(Object.freeze(new Proxy(array, { })));`,
    "a base class whose element was deleted": `class Base { } Base[0] = 1; class Derived extends Base { } delete Base[0]; Object.freeze(Base);`,
    "holes among integers": holes("[1]"),
    "holes among doubles": holes("[1.5]"),
    "holes from the start": holes("new Array(5)"),
    "empty arguments": `(function () { Object.create(arguments); Object.freeze(arguments); })();`,
    "empty strict arguments": `(function () { "use strict"; Object.create(arguments); Object.freeze(arguments); })();`,
    "fewer arguments than captured parameters": `(function (a) { (() => a)(); Object.create(arguments); Object.freeze(arguments); })();`,
    "arguments without their elements": `(function () { Object.create(arguments); delete arguments[0]; Object.freeze(arguments); })(1);`,
    "a trap that refuses": refused(`new Proxy(array, { preventExtensions: () => false })`),
    "a trap of a class that refuses": refused(`new Proxy(array, new class { preventExtensions() { return false; } })`, "seal"),
    "a getter for a trap that refuses": refused(`new Proxy(array, { get preventExtensions() { return () => false; } })`),
    "a trap for definitions that refuses": refused(`new Proxy(array, { defineProperty: () => false })`),
    "a trap for the keys that throws": refused(`new Proxy(array, { ownKeys() { throw 1; } })`),
    "a Proxy as the handler that refuses": refused(`new Proxy(array, new Proxy({ preventExtensions: () => false }, { }))`),
    "the global object as the handler that refuses": `function preventExtensions() { return false; }` + refused(`new Proxy(array, globalThis)`),
    "the target as the handler that refuses": refused(`new Proxy(array, Object.assign(array, { preventExtensions: () => false }))`),
    "a revoked Proxy": refused(`(({ proxy, revoke }) => (revoke(), proxy))(Proxy.revocable(array, { }))`),
    "a Proxy of another thread": refused(`new Thread(() => [Thread.restrict(new Proxy(array, { }))]).join()[0]`),
};
for (const [name, source] of Object.entries(harmless)) {
    testCase(`no bad time for ${name}`, () => {
        const realm = createGlobalObject();
        realm.loadString(source);
        shouldBe($vm.isHavingABadTime(realm), false);
    });
}

testCase("no stop for a RegExp of another thread", () => {
    const [regExp] = started(() => [Thread.restrict(/a/g)]).join();
    const freeze = () => shouldThrow(() => Object.freeze(regExp), ConcurrentAccessError);
    freeze();
    assert(!withStopsHeldUp(10000, freeze), "it has waited for the other threads");
});

// The names that the transitions to the object's structure are about, with "-" for none.
function transitionsOf(object) {
    return $vm.getStructureTransitionList(object).filter((_, i) => i % 5 === 3).slice(1).map(name => name ?? "-");
}

function testBoth(name, func) {
    testCase(name, () => ["seal", "freeze"].forEach(action => func(action)));
}

testBoth("an Error takes its transitions in the same order as without threads", action => {
    shouldBe(transitionsOf(Object[action](new Error))[0], "-");
});

testBoth("one transition for each property", action => {
    shouldBe(transitionsOf(Object[action](Object.assign(new Map, { a: 1, b: 2 }))).join(" "), "a b - a b");
});

for (const [name, source] of Object.entries({ "a class": "class { }", "a Map": "new Map", "an Error": "new Error" })) {
    testBoth(`${name} with 50 properties does not become a dictionary`, action => {
        const stores = Array.from({ length: 50 }, (_, i) => `object.p${i} = ${i};`).join(" ");
        const object = new Function(`const object = ${source}; ${stores} return object;`)();
        // A dictionary has forgotten its transitions.
        shouldBe(transitionsOf(Object[action](object)).filter(name => name === "p0").length, 2);
    });
}

testBoth("traps see the steps of the specification", action => {
    for (const hasTrapsAtFirst of [true, false]) {
        const steps = [];
        const log = (key, step) => key !== "first" && steps.push(step);
        const traps = {
            getOwnPropertyDescriptor: (target, key) => (log(key, `get ${key}`), Reflect.getOwnPropertyDescriptor(target, key)),
            defineProperty: (target, key, descriptor) => (log(key, `define ${key} ${JSON.stringify(descriptor)}`), Reflect.defineProperty(target, key, descriptor)),
        };
        const handler = hasTrapsAtFirst ? traps : { };
        const target = Object.defineProperties($vm.createImpureGetter({ }), Object.getOwnPropertyDescriptors({ first: 0, a: 1, get b() { return 2; } }));
        $vm.setImpureGetterDelegate(target, new Proxy({ }, { getOwnPropertyDescriptor() { Object.assign(handler, traps); } }));
        Object[action](new Proxy(target, handler));
        shouldBe(steps.join("; "), {
            freeze: `get a; define a {"writable":false,"configurable":false}; get b; define b {"configurable":false}`,
            seal: `define a {"configurable":false}; define b {"configurable":false}`,
        }[action]);
    }
});

// What cannot be frozen still throws.
shouldThrow(() => Object.freeze(new Uint8Array(1)), TypeError);
shouldThrow(() => Object.freeze(new Proxy(new Uint8Array(1), { })), TypeError);

end.open();
bystander.join();
shouldBe(failedCases, 0);
