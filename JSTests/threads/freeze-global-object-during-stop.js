//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/freezing.js", "caller relative");

// Behind a Proxy, Object.freeze() stops the other threads for the variables in the middle. What they change until then stays.
const cases = [
    ...["store", "value", "store to a receiver"].map(change => ["variable", change]),
    ...Object.keys(changes).map(change => ["named", change]),
];
for (const [key, change] of cases) {
    const realm = createGlobalObject();
    realm.loadString("var variable = 'old'; named = 'old';");
    let thread;
    withStopsHeldUp(300, release => {
        thread = started(() => {
            while (Object.isExtensible(realm))
                pause(1);
            const isAccepted = changes[change].run(realm, key);
            release();
            return isAccepted;
        });
        Object.freeze(new Proxy(realm, { }));
    });
    const expected = thread.join() ? changes[change].state : "value old";
    shouldBe(`${key}, ${change}: ${stateOf(realm, key)}`, `${key}, ${change}: ${expected}`);
    assert(Object.isFrozen(realm), `${key}, ${change}: not frozen`);
}
