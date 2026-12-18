function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value:\n${actual}\nexpected:\n${expected}`);
}

async function awaitsValue() { await 1; }
async function awaitsPromise(promise) { return await promise; }
function constructs() { return new Promise(resolve => resolve(1)); }
function chains(promise) { return promise.then(() => 1); }
function resolves() { return Promise.resolve(1); }
function rejects() { return Promise.reject(1).catch(() => { }); }
function combines() { return Promise.all([1]); }
const settled = Promise.resolve();
const cases = [awaitsValue, awaitsPromise, constructs, chains, resolves, rejects, combines];

function trace(func) {
    const ids = new Map([[settled, "s"]]);
    const events = [];
    const id = promise => {
        if (!ids.has(promise))
            ids.set(promise, ids.size);
        return ids.get(promise);
    };
    $vm.setPromiseHooks(
        (promise, parent) => events.push(`init ${id(promise)}${parent ? ` < ${id(parent)}` : ""}`),
        promise => events.push(`before ${id(promise)}`),
        promise => events.push(`after ${id(promise)}`),
        promise => events.push(`settled ${id(promise)}`));
    func(settled);
    drainMicrotasks();
    $vm.setPromiseHooks();
    return events.join(", ");
}

function warmUp() {
    for (let i = 0; i < testLoopCount; ++i) {
        for (const func of cases)
            func(settled);
        if (!(i % 100))
            drainMicrotasks();
    }
    drainMicrotasks();
}

const expected = [
    "init 1, init 2 < 1, settled 2, init 3 < 2, before 3, settled 1, settled 3, after 3",
    "init 1, init 2 < s, before 2, settled 1, settled 2, after 2",
    "init 1, settled 1",
    "init 1 < s, before 1, settled 1, after 1",
    "init 1, settled 1",
    "init 1, settled 1, init 2 < 1, before 2, settled 2, after 2",
    "init 1, init 2, settled 2, init 3 < 2, before 3, settled 1, settled 3, after 3",
];

// Code that was optimized before the hooks were set, and after.
for (let round = 0; round < 2; ++round) {
    warmUp();
    cases.forEach((func, index) => shouldBe(trace(func), expected[index]));
}

let calls = 0;
$vm.setPromiseHooks(() => ++calls);
warmUp();
$vm.setPromiseHooks();
shouldBe(calls, testLoopCount * 13);
warmUp();
shouldBe(calls, testLoopCount * 13);

// The hooks are for the promises of their realm.
{
    const other = $vm.createGlobalObject();
    const seen = [];
    const see = (...promises) => { seen.push(...promises); };
    $vm.setPromiseHooks(see, see, see, see);
    const foreign = other.eval("Promise.resolve().then(() => { })");
    Promise.prototype.then.call(Object.assign(foreign, { constructor: Promise }), () => { });
    (async () => { await foreign; })();
    drainMicrotasks();
    $vm.setPromiseHooks();
    if (!seen.length || seen.some(promise => promise instanceof other.Promise))
        throw new Error("a hook saw the promise of another realm");
}

// Unless both realms share them.
for (const [here, there] of [[true, true], [true, false], [false, true]]) {
    const other = $vm.createGlobalObject();
    globalThis.sharesPromiseHooks = here;
    other.sharesPromiseHooks = there;
    const makeInOtherRealm = other.eval("() => { const parent = Promise.resolve(); return [parent, parent.then(() => { })]; }");
    const makeInThisRealm = () => { const parent = Promise.resolve(); return [parent, parent.then(() => { })]; };
    const source = "(log, name) => (promise, parent) => { log.push([name, promise, parent]); }";
    for (const [makeHook, make] of [[eval(source), makeInOtherRealm], [other.eval(source), makeInThisRealm]]) {
        const log = [];
        $vm.setPromiseHooks(...["init", "before", "after", "settled"].map(name => makeHook(log, name)));
        const [parent, child] = make();
        drainMicrotasks();
        $vm.setPromiseHooks();
        const childEntries = log.filter(entry => entry[1] === child);
        shouldBe(childEntries.map(entry => entry[0]).join(), here && there ? "init,before,settled,after" : "");
        if (here && there)
            shouldBe(childEntries[0][2], parent);
    }
    delete globalThis.sharesPromiseHooks;
}

// The init hook of an await has the function that awaits below it, also after that was resumed.
{
    const awaited = Promise.resolve();
    async function waits() {
        await awaited;
        await awaited;
    }
    const callers = [];
    $vm.setPromiseHooks((promise, parent) => {
        if (parent === awaited)
            callers.push(new Error().stack.split("\n")[1].split("@")[0]);
    });
    waits();
    drainMicrotasks();
    $vm.setPromiseHooks();
    shouldBe(callers.join(), "waits,waits");
}
