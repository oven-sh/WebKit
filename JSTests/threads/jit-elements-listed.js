//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useConcurrentJIT=0")
load("./resources/harness.js", "caller relative");

// Two holes are filled in order, in sections, while other threads list the elements.
const late = 98, listings = [Object.values, o => Object.entries(o).map(entry => entry[1]), o => Object.values(Object.assign({ }, o))];
const objects = Array.from({ length: $vm.useJIT() ? 2000 : 100 }, () => {
    const object = { };
    for (let i = 1; i <= late + 1; ++i) {
        if (i !== late)
            object[i] = i;
    }
    return object;
});
const state = { object: objects[0], fence: 0, isDone: false };

function fill(object, round) {
    Atomics.store(state, "object", object);
    // An object becomes SharedRead once threads have met at it.
    for (let i = 100 + round % 200; i--;)
        object[1] = 1;
    object[0] = 0;
    Atomics.add(state, "fence", 1);
    object[late] = late;
}

// Optimized code is mostly done before a reader has come, so every other round is left to the inline caches.
const fillInBaseline = new Function(`return ${fill}`)();
noDFG(fillInBaseline);
noInline(fillInBaseline);

inParallel(listings.length + 1, index => {
    if (index === listings.length) {
        objects.forEach((object, round) => (round & 1 ? fill : fillInBaseline)(object, round));
        Atomics.store(state, "isDone", true);
    }
    while (!Atomics.load(state, "isDone")) {
        const values = listings[index](Atomics.load(state, "object"));
        assert(values[0] === 0 || !values.includes(late), "found only the later of two keys");
    }
});
