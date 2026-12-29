//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--useConcurrentJIT=0", "--sweepSynchronously=1", "--scribbleFreeCells=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

if ($vm.useDFGJIT())
    requiredTier = Math.max(requiredTier, 2);

// An exit from a call that is inlined in the middle of a bytecode leaves state in the VM until that call returns.
// Here the Threads of one VM return in the order in which they have exited, not in the reverse.
const count = 4;
const state = { arrived: 0, turn: -1 };

function waitUntil(key, wanted) {
    for (let value; (value = Atomics.load(state, key)) !== wanted;)
        Atomics.wait(state, key, value);
}

function advance(key) {
    Atomics.add(state, key, 1);
    Atomics.notify(state, key);
}

function waitForTurn(id) {
    advance("arrived");
    waitUntil("turn", id);
    return id;
}
noInline(waitForTurn);

// Each returns its argument, or its tier for a negative one.
const makers = [
    () => {
        const callee = id => id < 0 ? id : waitForTurn(id);
        return (...args) => {
            const id = callee(...args);
            return id < 0 ? +currentTier() : id;
        };
    },
    // Here that state has the only reference to the result of next().
    () => {
        const isDone = id => waitForTurn(id) < 0;
        noInline(isDone);
        class Result {
            constructor(value) { this.value = value; }
            get done() { return this.value < 0 ? false : isDone(this.value); }
        }
        class Iterable {
            constructor(id) { this.id = id; }
            [Symbol.iterator]() { return this; }
            next() { return new Result(this.id); }
        }
        return id => {
            for (const value of new Iterable(id))
                return value < 0 ? +currentTier() : value;
        };
    },
];

for (const make of makers) {
    Object.assign(state, { arrived: 0, turn: -1 });
    const threads = Array.from({ length: count }, (_, id) => new Thread(() => {
        // A function that has been down the other path would not exit there.
        const caller = (0, eval)(`(${make})() // ${id}`);
        noInline(caller);
        waitUntil("arrived", id);
        const tier = warmUp(() => caller(-1), 1000000);
        const result = caller(id);
        advance("turn");
        assert(tier >= requiredTier, "it was not compiled");
        return result;
    }));
    waitUntil("arrived", count);
    fullGC();
    advance("turn");
    threads.forEach((thread, id) => shouldBe(thread.join(), id));
}
