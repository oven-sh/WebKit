//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/promises.js", "caller relative");

// Each of these ends the fast paths of a realm, while other threads are on them. They behave as before, and count the uses.
const patches = [
    `const then = Promise.prototype.then; Promise.prototype.then = function (a, b) { used(); return then.call(this, a, b); }`,
    `Object.defineProperty(Promise.prototype, "constructor", { get() { used(); return Promise; } })`,
    `Object.defineProperty(Promise, Symbol.species, { get() { used(); return this; } })`,
    `const resolve = Promise.resolve; Promise.resolve = function (value) { used(); return resolve.call(this, value); }`,
    `Object.defineProperty(Object.prototype, "then", { __proto__: null, get() { used(); } })`,
];

async function work(i) {
    async function* source() {
        yield { i };
        yield* [Promise.resolve({ i })];
    }
    let sum = 0;
    for await (const value of source())
        sum += value.i;
    for (const value of await Promise.all([{ i }, Promise.resolve().then(() => Promise.resolve({ i })).finally(() => { })]))
        sum += value.i;
    return sum;
}

for (const patch of patches) {
    const realm = createGlobalObject();
    const uses = new ThreadLocal;
    const apply = realm.Function("used", patch).bind(null, () => { ++uses.value; });
    const run = realm.eval(`(${work})`);
    const state = { isPatched: false };
    inParallel(4, thread => {
        for (let i = 0, rounds = 0; rounds < 10; ++i) {
            if (!thread && i === 20) {
                apply();
                Atomics.store(state, "isPatched", true);
            }
            const wasPatched = Atomics.load(state, "isPatched");
            uses.value = 0;
            const result = run(i);
            drainMicrotasks();
            if (wasPatched) {
                assert(uses.value, patch);
                ++rounds;
            }
            shouldBe(outcomeOf(result).value, i * 4);
        }
    });
}
