function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value: ${actual}, expected ${expected}`);
}

async function withoutAwait() { return Promise.resolve(1); }
async function throws() { Promise.resolve(); throw 1; }
async function throwsInParameter(a = Promise.resolve(), b = null.x) { }
async function empty(a = Promise.resolve()) { }
async function* generator() { yield 1; yield Promise.resolve(2); }
async function iterates() { for await (const value of generator()); for await (const value of [1, Promise.resolve(2)]); }
const combines = () => Promise.all([1, Promise.resolve(2), { }]).then(() => Promise.race([1])).finally(() => { });
const ignore = () => { };

function trace(func) {
    const ids = new Map;
    let log = "";
    const hook = kind => promise => { log += kind + (ids.get(promise) ?? ids.set(promise, ids.size).get(promise)); };
    $vm.setPromiseHooks(hook("i"), hook("b"), hook("a"), hook("s"));
    const promise = func();
    const id = ids.get(promise);
    promise.catch(ignore);
    drainMicrotasks();
    $vm.setPromiseHooks();
    return `${id}:${log}`;
}

for (const func of [withoutAwait, throws, throwsInParameter, empty, iterates, combines]) {
    func().catch(ignore);
    drainMicrotasks();
    const expected = trace(func);
    if (func !== combines)
        shouldBe(expected.slice(0, 4), "0:i0");
    for (let round = 0; round < 3; ++round) {
        for (let i = 0; i < testLoopCount / 10; ++i)
            func().catch(ignore);
        drainMicrotasks();
        shouldBe(trace(func), expected);
    }
}

// In the middle of a function and of an iteration.
async function toggles(on) {
    let sum = 0;
    for (let i = 0; i < testLoopCount; ++i) {
        if (i === 3)
            $vm.setPromiseHooks(on ? ignore : undefined);
        sum += i & 1;
    }
    return sum;
}
for (const on of [true, false, true, false]) {
    let result;
    toggles(on).then(value => { result = value; });
    drainMicrotasks();
    shouldBe(result, testLoopCount >> 1);
}
for (const iterable of [() => (async function* () { for (let i = 0; i < 8; ++i) yield i; })(), () => [0, 1, 2, 3, 4, 5, 6, 7].map(i => Promise.resolve(i))]) {
    for (let mask = 0; mask < 256; ++mask) {
        let seen = "";
        (async () => {
            for await (const value of iterable()) {
                seen += value;
                $vm.setPromiseHooks(mask >> value & 1 ? ignore : undefined);
            }
        })();
        drainMicrotasks();
        $vm.setPromiseHooks();
        shouldBe(seen, "01234567");
    }
}

// A thenable job that was queued before the hooks were set runs in the async context of its resolve().
{
    $vm.setAsyncContext("resolver");
    new Promise(resolve => resolve(new Promise(ignore)));
    $vm.setAsyncContext(undefined);
    const seen = [];
    const record = () => { seen.push($vm.asyncContext()); };
    $vm.setPromiseHooks(record, record, record, ignore);
    drainMicrotasks();
    $vm.setPromiseHooks();
    shouldBe(seen.join(), "resolver,resolver,resolver");
}
