//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useConcurrentJIT=0")
load("./resources/harness.js", "caller relative");

// Two holes are filled in order, in sections, while other threads list the elements.
const late = 98, listings = [Object.values, o => Object.entries(o).map(entry => entry[1]), o => Object.values(Object.assign({ }, o))];
const objects = Array.from({ length: Math.min(testLoopCount, 2000) }, () => {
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

inParallel(listings.length + 1, index => {
    if (index === listings.length) {
        objects.forEach(fill);
        Atomics.store(state, "isDone", true);
    }
    while (!Atomics.load(state, "isDone")) {
        const values = listings[index](Atomics.load(state, "object"));
        assert(values[0] === 0 || !values.includes(late), "found only the later of two keys");
    }
});
