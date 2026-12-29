//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Object.defineProperty() gives a property another value and makes it read-only in one step. So a compareExchange() that finds the new value throws.
const shared = { haveSeenBoth: 0, isOver: 0 };
const numberOfObjects = 500;
const rounds = 20;
const readers = Array.from({ length: 3 }, () => new Thread(() => {
    const seen = { [-1]: 0, 0: 0, error: 0 };
    let hasSeenBoth = false;
    while (!Atomics.load(shared, "isOver")) {
        if (!hasSeenBoth && seen[0] && seen.error) {
            hasSeenBoth = true;
            Atomics.add(shared, "haveSeenBoth", 1);
        }
        const { current } = shared;
        if (!current)
            continue;
        try {
            for (let i = 0; i < 4; i++)
                seen[Atomics.compareExchange(current, "y", 1, 2)]++;
        } catch (error) {
            assert(error instanceof TypeError);
            seen.error++;
        }
    }
    return seen;
}));

for (let round = 0; round < rounds; round++) {
    for (let i = 0; i < numberOfObjects; i++) {
        const object = { x: 1, y: 0 };
        shared.current = object;
        for (let spins = i & 31; spins--;)
            Atomics.load(shared, "isOver");
        Object.defineProperty(object, "y", { value: -1, writable: false });
        shouldBe(object.y, -1);
        shouldBe(Object.keys(object).join(), "x,y");
    }
}
// The readers may not have had a core yet.
for (const end = preciseTime() + 30; Atomics.load(shared, "haveSeenBoth") < readers.length && preciseTime() < end;) {
    const object = { x: 1, y: 0 };
    shared.current = object;
    Atomics.wait(shared, "isOver", 0, 1);
    Object.defineProperty(object, "y", { value: -1, writable: false });
    Atomics.wait(shared, "isOver", 0, 1);
}
Atomics.store(shared, "isOver", 1);
for (const reader of readers) {
    const seen = reader.join();
    assert(seen[0] && seen.error, JSON.stringify(seen));
    shouldBe(seen[-1], 0);
}
