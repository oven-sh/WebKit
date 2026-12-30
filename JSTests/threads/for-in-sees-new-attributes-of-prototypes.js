//@ skip unless $jitTests and supportsJSThreads? and $hostOS == "linux" and $architecture == "x86_64"
//@ slow!
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", *NO_CJIT_OPTIONS, *WARM_OPTIONS)
//@ run("dfg", "-e", "globalThis.requiredTier=2")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Object.defineProperty() gives an inherited property a value and makes it enumerable. Whoever has read the value finds the key in for-in.
// No holder has another enumerable key, because the lookup of that would wait for the holder's lock.
const makers = {
    prototype: () => {
        const holder = { y: 0 };
        return { holder, object: Object.create(holder) };
    },
    "prototype of the prototype": () => {
        const holder = { y: 0 };
        const object = Object.create(Object.create(holder));
        object.own = 1;
        return { holder, object };
    },
    "property in the butterfly": () => {
        const holder = {};
        for (let i = 0; i < 20; i++)
            holder["hidden" + i] = i;
        holder.y = 0;
        for (let i = 0; i < 20; i++)
            Object.defineProperty(holder, "hidden" + i, { enumerable: false });
        return { holder, object: Object.create(holder) };
    },
    "prototype that is an array": () => {
        const holder = [];
        holder.y = 0;
        return { holder, object: Object.create(holder) };
    },
};

// The change waits for the reader after every so many of its instructions: words[0] counts down, and words[1] is the request.
const words = new Int32Array(new SharedArrayBuffer(12)), [countdown, request, stage] = [0, 1, 2];
const isReady = 1, isOver = 2, instructionsBetweenReads = 101;

let numberOfRaces = 0;
function race(make) {
    const { holder, object } = make();
    // Functions of its own: only optimized code that has seen one structure reads the value while the holder is locked.
    const [readY, listsY] = new Function(`/* ${numberOfRaces++} */
        return [(holder, out) => { out.y = holder.y; return currentTier(); }, object => {
            let found = false;
            for (const key in object)
                found ||= key === "y";
            return found;
        }];`)();
    noInline(readY);
    listsY(object);
    Object.defineProperty(holder, "y", { enumerable: false });
    words.fill(0);
    const read = () => {
        const out = { y: 0 };
        let readsDuringChange = 0, errors = 0;
        try {
            shouldReachTier("the read of the value", () => {
                listsY(object);
                return readY(holder, out);
            });
        } finally {
            Atomics.store(words, stage, isReady);
        }
        while (Atomics.load(words, stage) !== isOver) {
            if (Atomics.compareExchange(words, request, 1, 2) !== 1)
                continue;
            readY(holder, out);
            // Before the change of the value, for-in may wait for its end.
            if (out.y) {
                readsDuringChange++;
                errors += !listsY(object);
            }
            words[countdown] = instructionsBetweenReads;
            Atomics.store(words, request, 0);
        }
        return { readsDuringChange, errors };
    };
    noDFG(read);
    const reader = new Thread(read);
    while (Atomics.load(words, stage) !== isReady) { }

    const descriptor = { value: 1, enumerable: true };
    words[countdown] = instructionsBetweenReads;
    $vm.meetBetweenInstructions(words, true, true);
    Object.defineProperty(holder, "y", descriptor);
    $vm.meetBetweenInstructions();
    Atomics.store(words, stage, isOver);
    return reader.join();
}

for (const [name, make] of Object.entries(makers)) {
    let reads = 0;
    for (let i = 0; i < 100 && reads < 3; i++) {
        const { readsDuringChange, errors } = race(make);
        assert(!errors, `${name}: ${errors} of ${readsDuringChange} times, for-in did not list the key after its value was read`);
        reads += readsDuringChange;
    }
    assert(reads, `${name}: the reader never came between the value and the attributes`);
}
