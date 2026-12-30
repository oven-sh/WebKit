//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/freezing.js", "caller relative");

// Object.freeze() and Object.seal() stop the other threads, if they have to, before they change anything. So who sees that one of these objects is not
// extensible any more finds it frozen or sealed. That does not hold for a Proxy, or if JavaScript runs or a thread backs off: see freeze-loses-no-write*.js.
function race(action, target, { before = () => { }, meanwhile = () => { } } = { }) {
    target.named = "old";
    const keys = 0 in target ? [0, "named"] : ["named"];
    let thread;
    withStopsHeldUp(200, release => {
        const prepared = new Latch;
        thread = started(() => {
            before();
            prepared.open();
            meanwhile();
            while (Object.isExtensible(target)) { }
            const accepted = (action === "freeze" ? ["store", "delete", "accessor"] : ["delete", "accessor"]).find(change => keys.some(key => changes[change].run(target, key)));
            release();
            return accepted;
        });
        prepared.wait();
        pause(10);
        Object[action](target);
    });
    shouldBe(thread.join(), undefined);
    for (const key of keys)
        shouldBe(stateOf(target, key), "value old");
    shouldHaveLevel(action, target);
}

function prototypeWithElement(source) {
    const realm = createGlobalObject();
    const target = realm.loadString(source);
    target[0] = "old";
    realm.Object.create(target);
    return target;
}

const sources = {
    "a class": "(class { })",
    "a global object": "globalThis",
    "an arguments object": "(function () { return arguments; })(1)",
    "a Map": "new Map",
};
for (const [name, source] of Object.entries(sources)) {
    for (const action of ["freeze", "seal"])
        testCase(`${name} with an element and an heir: ${action}`, () => race(action, prototypeWithElement(source)));
}

// Only the DFG and compiled code store a lastIndex without the lock.
testCase("a RegExp that two threads have used", () => {
    const regExp = /a/g;
    regExp.test("ba");
    race("freeze", regExp, { before: () => regExp.test("ba") });
});

testCase("a RegExp that becomes global meanwhile", () => {
    for (let round = 0; round < 10; round++) {
        const regExp = prototypeWithElement("/b/");
        for (let i = 0; i < 2000; i++)
            regExp[i] = "old";
        race("freeze", regExp, { meanwhile() { try { regExp.compile("a", "g"); } catch { } } });
    }
});

testCase("a global object that gets its first heir meanwhile", () => {
    for (let round = 0; round < 20; round++) {
        const realm = createGlobalObject();
        realm[0] = "old";
        // To list these takes a while.
        for (let i = 0; i < 2000; i++)
            realm[`p${i}`] = i;
        const shared = { turns: 0 };
        const thread = started(() => {
            while (Object.isExtensible(realm))
                Atomics.add(shared, "turns", 1);
            Object.create(realm);
            return delete realm[0];
        });
        // Until both have a core, if there are two.
        for (let turns = 0, end = preciseTime() + 0.05; turns < 100 && preciseTime() < end;)
            turns += !!Atomics.exchange(shared, "turns", 0);
        Object.freeze(realm);
        shouldBe(thread.join(), false);
        shouldHaveLevel("freeze", realm);
    }
});

// A request to terminate can arrive at any time.
for (const handler of [Object.create([]), Thread.restrict({ })]) {
    const proxy = new Proxy({ }, handler);
    for (let i = 0; i < 20; i++) {
        try {
            $vm.callWithTimeLimit(() => {
                for (;;)
                    Object.freeze(proxy);
            }, 1);
        } catch { }
    }
}
shouldBe(failedCases, 0);
