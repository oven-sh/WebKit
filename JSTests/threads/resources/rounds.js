load("./harness.js", "caller relative");
load("./tiers.js", "caller relative");

// A new strict function that has run in the required tier on this thread. `train` calls it once.
function optimized(parameters, body, train) {
    const probe = new Int32Array(1);
    const func = new Function("probe", `"use strict"; /* ${++optimized.count} */
        return function (${parameters}) { probe[0] = currentTier(); ${body} };`)(probe);
    noInline(func);
    let turn = 0;
    shouldReachTier(body, () => {
        train(func, turn++);
        return probe[0];
    });
    return func;
}
optimized.count = 0;

// Each round has a new object, which another thread changes while this one uses it. The two take turns at making it, to own it.
function race(rounds, make, change, use, check = () => { }) {
    const state = { object: null, step: 0 };
    const waitFor = step => {
        for (let seen, spins = 0; (seen = Atomics.load(state, "step")) < step;) {
            if (++spins > 1000)
                Atomics.wait(state, "step", seen, 1);
        }
        return state.step !== Infinity;
    };
    const advance = () => Atomics.add(state, "step", 1);
    const other = new Thread(() => {
        try {
            for (let round = 0; round < rounds && waitFor(4 * round); ++round) {
                state.object = round % 2 ? make() : null;
                advance();
                if (waitFor(4 * round + 2))
                    change(state.object, round);
                advance();
            }
        } catch (error) {
            Atomics.store(state, "step", Infinity);
            print(`The other thread has thrown ${error}`);
            throw error;
        }
    });
    try {
        for (let round = 0; round < rounds && waitFor(4 * round + 1); ++round) {
            const object = state.object ??= make();
            advance();
            let turns = 0;
            do
                use(object, turns++);
            while (Atomics.load(state, "step") < 4 * round + 3);
            check(object, turns);
            advance();
        }
    } finally {
        Atomics.store(state, "step", Infinity);
        other.join();
    }
}
noDFG(race);

// It has the shape of its value, whatever has become of earlier ones.
function filled(length, value) {
    const array = Reflect.construct(Array, [length]).fill(Number.isInteger(value) ? value | 0 : value);
    shouldBe($vm.indexingMode(array), "ArrayWith" + (typeof value !== "number" ? "Contiguous" : Number.isInteger(value) ? "Int32" : "Double"));
    return array;
}
noDFG(filled);
