//@ requireOptions("--useJSThreads=1")
load("./resources/freezing.js", "caller relative");

// Who freezes or seals a global object holds its lock, and takes that of its proxy for each element. A store to it as the receiver takes them
// in the other order, so one of the two lets go. What the other thread then does to an element stays, and the first gets no error.
const ways = {
    "the global object": realm => realm,
    "a Proxy": realm => new Proxy(realm, { }),
    "a Proxy as the handler": realm => new Proxy(realm, new Proxy({ }, { })),
};

function race(wrap, action, change, round) {
    // On one core it has to outlast a time slice.
    const length = 500 << Math.min(round >> 1, 7);
    const realm = createGlobalObject();
    realm.other = 0;
    for (let i = 0; i < length; i++)
        realm[i] = "old";
    const shared = { isOver: false };
    const receiver = started(() => {
        while (!Atomics.load(shared, "isOver"))
            Reflect.set({ }, "other", 1, realm);
    });
    const changer = started(() => {
        const accepted = [];
        while (Object.isExtensible(realm)) { }
        // The first element that can still be changed is the one that is being defined.
        for (let i = 0; i < length - 1 && !Atomics.load(shared, "isOver"); i++) {
            if (!changes[change].run(realm, i))
                continue;
            accepted.push(i++);
            while (Object.getOwnPropertyDescriptor(realm, i).configurable && !Atomics.load(shared, "isOver")) { }
        }
        return accepted;
    });
    try {
        Object[action](wrap(realm));
    } finally {
        Atomics.store(shared, "isOver", true);
        receiver.join();
    }
    const accepted = changer.join();
    for (const index of accepted)
        shouldBe(stateOf(realm, index), changes[change].state);
    shouldHaveLevel(action, realm);
    return accepted.length;
}

for (const [name, wrap] of Object.entries(ways)) {
    for (const [action, change] of [["freeze", "accessor"], ["freeze", "delete"], ["seal", "delete"]])
        testCase(`${name}: ${action}, ${change}`, () => untilAccepted(5, 200, round => race(wrap, action, change, round)));
}
shouldBe(failedCases, 0);
