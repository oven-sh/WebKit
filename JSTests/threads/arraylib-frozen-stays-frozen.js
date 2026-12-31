//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Defining an element of an array that is frozen in place moves its elements to a sparse map.
const state = { array: Object.freeze([1]), done: false };
inParallel(2, t => {
    if (t) {
        while (!Atomics.load(state, "done"))
            shouldBe(Object.isExtensible(state.array), false);
        return;
    }
    for (let i = 0; i < 1000; ++i)
        Reflect.defineProperty(state.array = Object.freeze(new Array(20).fill(1)), 0, { value: 1 });
    Atomics.store(state, "done", true);
});
