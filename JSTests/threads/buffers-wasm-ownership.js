//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

const module = new WebAssembly.Module(wasmBytes.own);
const instantiate = (callback = x => x + 1) => new WebAssembly.Instance(module, { env: { callback } }).exports;
const refuses = func => shouldThrow(func, ConcurrentAccessError);

// One module, an instance for each thread.
inParallel(4, thread => {
    const self = Thread.current;
    const exports = instantiate(x => Thread.current === self ? x + thread : -1);
    for (let i = 0; i < 3000; ++i)
        shouldBe(exports.callBack(i), i + thread);
    shouldThrow(exports.callIndirect, WebAssembly.RuntimeError);
    const recursive = instantiate(x => recursive.callBack(x));
    shouldThrow(recursive.callBack, RangeError);
});

// What throws was allocated by another thread than what catches.
for (const callback of [() => { throw 1; }, Map.prototype.get]) {
    inParallel(2, () => {
        const { catches } = new WebAssembly.Instance(new WebAssembly.Module(wasmBytes.catcher), { env: { callback } }).exports;
        for (let i = 0; i < 2000; ++i)
            shouldBe(catches(), 1);
    });
}

const main = instantiate();
const callAnswer = () => main.answer();
for (let i = 0; i < 1000; ++i)
    shouldBe(callAnswer(), 42);

new Thread(() => {
    refuses(callAnswer);
    refuses(main.answer.bind(null));
    refuses(() => Reflect.apply(main.answer, null, []));
    refuses(() => new Int8Array(1).map(main.answer));
    refuses(() => +{ valueOf: main.answer });
    refuses(() => Object.defineProperty({ }, "x", { get: main.answer }).x);
    refuses(() => main.table.get(0));
    refuses(() => main.table.grow(1));
    refuses(() => main.memory.buffer);
    refuses(() => main.memory.grow(1));
    refuses(() => instantiate(main.callBack));

    const own = instantiate();
    const importer = new WebAssembly.Module(wasmBytes.importer);
    new WebAssembly.Instance(importer, { env: own });
    refuses(() => new WebAssembly.Instance(importer, { env: { ...own, table: main.table } }));
    refuses(() => new WebAssembly.Instance(importer, { env: { ...own, memory: main.memory } }));

    for (const call of [own.callIndirect, own.tailCallIndirect, own.callRef, own.tailCallRef]) {
        for (let round = 0; round < 4; ++round) {
            own.table.set(0, main.answer);
            shouldBe(own.table.get(0), main.answer);
            refuses(() => call(main.answer));
            own.table.set(0, own.answer);
            for (let i = 0; i < 2000; ++i)
                shouldBe(call(own.answer), 42);
        }
    }
}).join();
refuses(() => new Thread(main.answer).join());

const global = new WebAssembly.Global({ value: "externref", mutable: true });
new Thread(() => { global.value = { x: 1 }; }).join();
fullGC();
shouldBe(global.value.x, 1);

asyncTest(async () => {
    await shouldReject(new Thread(() => Promise.resolve().then(main.answer)).asyncJoin(), ConcurrentAccessError);

    shouldBe(await new Thread(async () => {
        const { instance } = await WebAssembly.instantiate(wasmBytes.own, { env: { callback: x => x } });
        return instance.exports.answer();
    }).asyncJoin(), 42);

    if (!WebAssembly.promising)
        return;
    const suspendOn = promise => WebAssembly.promising(instantiate(new WebAssembly.Suspending(() => promise)).callBack)(0);
    shouldBe(await new Thread(() => suspendOn(new Thread(() => (fullGC(), 7)).asyncJoin())).asyncJoin(), 7);
    await shouldReject(new Thread(() => WebAssembly.promising(main.answer)()).asyncJoin(), ConcurrentAccessError);

    // Only suspended frames of another thread refer to these.
    const objects = Array.from({ length: 50 }, (_, i) => ({ value: [i] }));
    const weakRefs = objects.map(object => new WeakRef(object));
    releaseWeakRefs();
    await new Thread(async () => {
        const { promise, resolve } = Promise.withResolvers();
        const keep = WebAssembly.promising(instantiate(new WebAssembly.Suspending(() => promise)).keep);
        const results = weakRefs.map(() => keep(objects.shift()));
        fullGC();
        resolve();
        (await Promise.all(results)).forEach((object, i) => shouldBe(weakRefs[i].deref(), object));
    }).asyncJoin();

    // The frames go on on their own thread, whichever settles the promise.
    const { promise, resolve } = Promise.withResolvers();
    const outcome = suspendOn(promise);
    new Thread(resolve, 1).join();
    shouldBe(await outcome, 1);

    // Those of a Thread that has ended cannot follow the reaction to another.
    const late = Promise.withResolvers();
    const [refusal] = new Thread(() => [suspendOn(late.promise).catch(error => error)]).join();
    late.resolve(1);
    assert(await refusal instanceof ConcurrentAccessError);
});
