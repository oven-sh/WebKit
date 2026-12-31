//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useGC=0", "--jsThreadCarriers=4")
load("./resources/rounds.js", "caller relative");

// While another thread has the lock of a Map or a Set, a lookup goes ahead and a change waits.
const [missing, isWarm, isDone] = [0, 1, 2];
const makeMap = () => new Map([[1, "one"], ["two", 2]]);
const makeSet = () => new Set([1, "two"]);

function test(make, condition, shouldWait) {
    const table = make(), words = new Int32Array(new SharedArrayBuffer(12));
    const set = (index, value) => (Atomics.store(words, index, value), Atomics.notify(words, index));
    const waitUntilLocked = () => {
        while (Atomics.wait(words, missing, 2, 1) !== "not-equal") { }
    };
    // A read of the table's properties that is not cached yet would wait.
    const body = "return " + condition.replace(/(\w+)\(/g, `${table.constructor.name}.prototype.$1.call(table, `);
    words[missing] = 2;
    const user = new Thread(() => {
        let use;
        try {
            use = optimized("table", body, func => func(make()));
        } finally {
            set(isWarm, 1);
        }
        waitUntilLocked();
        const result = use(table);
        set(isDone, 1);
        return result;
    });
    Atomics.wait(words, isWarm, 0);
    const holder = new Thread(() => $vm.lockAroundEngineLock([], table, { }, words));
    waitUntilLocked();
    const hasWaited = Atomics.wait(words, isDone, 0, shouldWait ? 20 : 20000) === "timed-out";
    set(missing, 0);
    holder.join();
    assert(user.join(), condition);
    assert(hasWaited === shouldWait, `${condition} has ${hasWaited ? "" : "not "}waited`);
}

test(makeMap, "get(1) === 'one' && get('two') === 2 && get(3) === undefined", false);
test(makeMap, "getOrInsert('two', 0) === 2", false);
test(makeMap, "getOrInsert(3, 0) === 0", true);
for (const make of [makeMap, makeSet]) {
    test(make, "has(1) && has('two') && !has(3)", false);
    test(make, "delete(1)", true);
}
