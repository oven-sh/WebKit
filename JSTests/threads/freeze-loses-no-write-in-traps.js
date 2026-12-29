//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/freezing.js", "caller relative");

// Another thread changes a property while Object.freeze() or Object.seal() runs code of a Proxy's handler, which has no defineProperty trap.
// The change is still there afterwards, and the first thread gets no error.
const after = (result, meanwhile) => (meanwhile(), result);
const handlers = {
    "ownKeys": (key, meanwhile) => ({ ownKeys: target => after(Reflect.ownKeys(target), meanwhile) }),
    "getOwnPropertyDescriptor": (key, meanwhile) => ({
        getOwnPropertyDescriptor: (target, name) => after(Reflect.getOwnPropertyDescriptor(target, name), () => name === key && meanwhile()),
    }),
    "the lookup of defineProperty": (key, meanwhile, target) => {
        let keysAhead = Reflect.ownKeys(target).indexOf(key);
        return new Proxy({ }, { get: (_, trap) => after(undefined, () => trap === "defineProperty" && !keysAhead-- && meanwhile()) });
    },
};
const targets = [
    () => ({ }),
    () => [],
    () => class { },
    () => /a/g,
    () => new Error,
    () => (function () { return arguments; })(1),
    () => $vm.toUncacheableDictionary({ a: 1 }),
    () => createGlobalObject(),
];

function race(makeHandler, action, change, target, key) {
    target[key] = "old";
    if (change === "value")
        Object.defineProperty(target, key, { get: () => "old" });
    let isAccepted;
    const meanwhile = () => { isAccepted = started(() => changes[change].run(target, key)).join(); };
    Object[action](new Proxy(target, makeHandler(key, meanwhile, target)));
    shouldBe(isAccepted, true);
    shouldBe(stateOf(target, key), changes[change].state);
    shouldHaveLevel(action, target);
}

for (const [name, action, ...changeNames] of [
    ["ownKeys", "freeze", "delete"],
    ["ownKeys", "seal", "delete"],
    ["getOwnPropertyDescriptor", "freeze", "delete", "accessor", "value"],
    ["the lookup of defineProperty", "freeze", "delete", "accessor", "value"],
    ["the lookup of defineProperty", "seal", "delete"],
]) {
    for (const change of changeNames) {
        testCase(`${name}: ${action}, ${change}`, () => {
            for (const make of targets) {
                for (const key of ["0", "named"])
                    race(handlers[name], action, change, make(), key);
            }
        });
    }
}
shouldBe(failedCases, 0);
