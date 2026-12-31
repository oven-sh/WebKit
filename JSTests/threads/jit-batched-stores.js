//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useFTLJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--thresholdForJITAfterWarmUp=20", "--thresholdForOptimizeAfterWarmUp=60", "--thresholdForOptimizeAfterLongWarmUp=60", "--thresholdForFTLOptimizeAfterWarmUp=200")
//@ requireOptions("-e", "globalThis.hasWeakMemoryOrder=true") if $architecture != "x86_64"
load("./resources/harness.js", "caller relative");

// Object.assign() gives an object many properties at once. Who has seen a value that it has replaced does not get the old one out of optimized code.
let optimized = 0;
const rounds = 200;
for (let round = 0; round < rounds; round++) {
    const { target, read } = loadString(`
        const make${round} = () => ({ u${round}: 0, x: 1 });
        const target${round} = make${round}();
        // Another object gets a property first, so nobody watches the structure.
        make${round}().other${round} = 1;
        ({
            target: target${round},
            read(object) {
                const first = object.x;
                const second = target${round}.x;
                return first === 2 && second === 1;
            },
        })`);
    noInline(read);
    const source = { added: 1, x: 2 };
    for (let i = 0; i < 40; i++)
        source[`more${i}`] = i;
    const progress = { warm: 0 };
    const reader = new Thread(() => {
        for (let i = 0; i < 1e5 && !numberOfDFGCompiles(read); i++)
            read(target);
        Atomics.store(progress, "warm", 1);
        let wentBack = false;
        while (target.more39 === undefined)
            wentBack |= read(target);
        assert(!wentBack, "got a new value and then the old one");
        return numberOfDFGCompiles(read) > 0;
    });
    while (!Atomics.load(progress, "warm")) { }
    for (let i = round; i--;)
        Atomics.load(progress, "warm");
    Object.assign(target, source);
    optimized += reader.join();
}
assert(optimized > rounds / 2, `only ${optimized} of ${rounds} ran optimized code`);

// What it adds is there as soon as a value that it replaces afterwards.
{
    const read = loadString(`(function (state) { const done = ${hasWeakMemoryOrder ? "Atomics.load(state, 'done')" : "state.done"}, result = state.result; return done && result === undefined; })`);
    noInline(read);
    const shared = { state: { done: false }, isOver: 0 };
    const readers = Array.from({ length: 3 }, () => new Thread(() => {
        let wrong = 0;
        while (!Atomics.load(shared, "isOver")) {
            const { state } = shared;
            for (let i = 0; i < 20; i++)
                wrong += read(state);
        }
        return wrong;
    }));
    const source = { result: 42, done: true };
    for (let i = 0; i < 1e5; i++) {
        const state = shared.state = { done: false };
        for (let spins = i & 15; spins--;)
            Atomics.load(shared, "isOver");
        Object.assign(state, source);
    }
    Atomics.store(shared, "isOver", 1);
    shouldBe(readers.map(reader => reader.join()).join(), "0,0,0");
}
