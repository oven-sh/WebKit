// Runs a test that was written for one thread inside Threads.
//
//   jsc --useJSThreads=1 --useDollarVM=1 run-in-threads.js -- <number of Threads> <test>
//
// One Thread runs it in the main realm. Several run it at the same time, in a realm each, because tests change their built-ins.
// Each first shows that it gets code to the required tier.
((count, path) => {
    // The test may declare any name, or expect it to be missing.
    delete globalThis.arguments;
    const helpers = createGlobalObject();
    helpers.requiredTier = globalThis.requiredTier;
    helpers.loadString(readFile("./tiers.js", "caller relative"));
    const probe = helpers.eval("() => { for (let i = 0; i < 100; ++i) { } return +currentTier(); }");

    const { add, load, notify, wait } = Atomics;
    const gate = { ready: 0 };
    const realms = Array.from({ length: count }, () => count > 1 ? createGlobalObject() : globalThis);
    // The timers of a realm that is collected never fire.
    if (count > 1)
        globalThis.realms = realms;
    const threads = realms.map(realm => {
        const thread = new Thread(() => {
            const tier = helpers.warmUp(probe);
            add(gate, "ready", 1);
            notify(gate, "ready");
            for (let ready; (ready = load(gate, "ready")) <= count;)
                wait(gate, "ready", ready);
            if (tier < helpers.requiredTier)
                throw new Error(`a Thread stayed in the ${helpers.tierNames[tier]}`);
            realm.load(path);
        });
        return thread.join.bind(thread);
    });
    // A join() before that could run the Thread on this one's VM.
    for (let ready; (ready = load(gate, "ready")) < count;)
        wait(gate, "ready", ready);
    add(gate, "ready", 1);
    notify(gate, "ready");
    for (let i = 0; i < count; ++i)
        threads[i]();
})(+arguments[0], arguments[1]);
