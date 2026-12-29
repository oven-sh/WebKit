//@ requireOptions("--useJSThreads=1", "--takeEveryNthExitOfThreads=200", "--validateSharedAccesses=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// An invalidation point or a repeated test is never behind an effect of the bytecode that it exits to.
const counts = { handlers: 0, getters: 0 };
const handler = () => { ++counts.handlers; };
function register(promise) { promise.then(handler); return currentTier(); }
noInline(register);

const getters = [function () { ++counts.getters; return !this.left; }, function () { counts.getters += 1; return this.left === 0; }];
const results = [2, 1, 0].map(left => Object.defineProperty({ left }, "done", { get: getters[left & 1] }));
const iterable = { index: 0, [Symbol.iterator]() { this.index = 0; return this; }, next() { return results[this.index++]; } };
function iterate(list) { for (const _ of list) { } return currentTier(); }
noInline(iterate);

let calls = 0;
new Thread(() => {
    const step = () => {
        ++calls;
        return Math.min(register(Promise.resolve()), iterate(iterable), iterate([1, 2]));
    };
    noDFG(step);
    warmUp(step);
    for (let i = 0; i < 5000; ++i)
        step();
    drainMicrotasks();
}).join();
drainMicrotasks();
shouldBe(counts.handlers, calls);
shouldBe(counts.getters, 3 * calls);
