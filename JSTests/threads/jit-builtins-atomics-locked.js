//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useGC=0", "--jsThreadCarriers=4")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// While another thread has an object's lock, Atomics that change it wait. With the JITs, those that only load do not.
const changes = ["store(object, 'y', 1)", "add(object, 'y', 1)", "exchange(object, 'y', 1)", "compareExchange(object, 'y', 0, 1)"];
const loads = jscOptions().useJSThreadsJIT && jscOptions().useJIT ? ["load(object, 'y')", "compareExchange(object, 'y', 5, 1)"] : [];
const [missing, isWarm, isDone] = [0, 1, 2];
const make = () => ({ y: 0 });

for (const operation of [...changes, ...loads]) {
    const use = new Function("object", `Atomics.${operation}; return currentTier();`);
    noInline(use);
    const object = make(), words = new Int32Array(new SharedArrayBuffer(12));
    const set = (index, value) => (Atomics.store(words, index, value), Atomics.notify(words, index));
    const waitUntilLocked = () => {
        while (Atomics.wait(words, missing, 2, 1) !== "not-equal") { }
    };
    words[missing] = 2;
    const user = new Thread(() => {
        try {
            shouldReachTier(operation, () => use(make()));
        } finally {
            set(isWarm, 1);
        }
        waitUntilLocked();
        use(object);
        set(isDone, 1);
    });
    Atomics.wait(words, isWarm, 0);
    const holder = new Thread(() => $vm.lockAroundEngineLock([], object, { }, words));
    waitUntilLocked();
    const onlyLoads = loads.includes(operation);
    const hasWaited = Atomics.wait(words, isDone, 0, onlyLoads ? 20000 : 20) === "timed-out";
    set(missing, 0);
    holder.join();
    user.join();
    assert(hasWaited !== onlyLoads, `${operation} has ${hasWaited ? "" : "not "}waited`);
    shouldBe(object.y, +!onlyLoads);
}
