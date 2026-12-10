//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

const length = 100000;
const threads = 4;

// Threads take turns at the holes of an ArrayStorage, so an array that is sized for them must not be one.
for (const make of [() => new Array(length), () => Object.assign([], { length })]) {
    for (const [valueAt, indexOf] of [[i => i, value => value], [i => i + 0.5, value => value - 0.5], [i => ({ i }), value => value.i]]) {
        const results = make();
        assert(!$vm.indexingMode(results).includes("ArrayStorage"));
        inParallel(threads, id => {
            for (let i = id * length / threads; i < (id + 1) * length / threads; ++i)
                results[i] = valueAt(i);
        });
        assert(!$vm.indexingMode(results).includes("ArrayStorage"));
        edenGC();
        for (let i = 0; i < length; ++i)
            shouldBe(indexOf(results[i]), i);
    }
}

// The keys are those of one instant, although holes are filled while they are listed.
for (let round = 0; round < 10; ++round) {
    const count = 1000;
    const array = new Array(20000);
    const state = { isDone: false, lists: 0, fence: 0 };
    array[0] = array[array.length - 1] = 0;
    inParallel(3, id => {
        if (!id) {
            while (Atomics.load(state, "lists") < 2)
                array[0] = 0;
            for (let i = 1; i < count; ++i) {
                array[i] = i;
                Atomics.add(state, "fence", 1);
                array[array.length - 1 - i] = i;
                Atomics.add(state, "fence", 1);
            }
            Atomics.store(state, "isDone", true);
            return;
        }
        while (!Atomics.load(state, "isDone")) {
            const keys = Object.keys(array);
            const inFront = keys.findIndex(key => key >= count);
            const atBack = keys.length - inFront;
            assert(inFront === atBack || inFront === atBack + 1, `${inFront} keys in front and ${atBack} at the back`);
            Atomics.add(state, "lists", 1);
        }
    });
}
