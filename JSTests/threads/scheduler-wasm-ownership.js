//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

const module = new WebAssembly.Module(wasmBytes.own);
const instantiate = (callback = x => x) => new WebAssembly.Instance(module, { env: { callback } }).exports;
const refuses = func => shouldThrow(func, ConcurrentAccessError);

function makeAndWarmUp()
{
    const exports = instantiate();
    const call = () => exports.answer() | 0;
    for (let i = 0; i < 1000; ++i)
        shouldBe(call(), 42);
    return { ...exports, call };
}

function cannotUse(other)
{
    refuses(other.call);
    refuses(() => +{ valueOf: other.answer });
    refuses(() => other.table.get(0));
    refuses(() => other.memory.grow(1));
    refuses(() => instantiate(other.callBack));

    const own = instantiate();
    const importer = new WebAssembly.Module(wasmBytes.importer);
    refuses(() => new WebAssembly.Instance(importer, { env: { ...own, table: other.table } }));
    refuses(() => new WebAssembly.Instance(importer, { env: { ...own, memory: other.memory } }));

    const { answer } = instantiate();
    for (const call of [own.callIndirect, own.tailCallIndirect, own.callRef, own.tailCallRef]) {
        for (let round = 0; round < 4; ++round) {
            own.table.set(0, other.answer);
            refuses(() => call(other.answer));
            own.table.set(0, answer);
            for (let i = 0; i < 2000; ++i)
                shouldBe(call(answer), 42);
        }
    }
}

new Thread(cannotUse, new Thread(makeAndWarmUp).join()).join();
new Thread(() => new Thread(cannotUse, makeAndWarmUp()).join()).join();

asyncTest(async () => {
    const call = async () => (await WebAssembly.instantiate(wasmBytes.own, { env: { callback: x => x } })).instance.exports.answer();
    for (const result of Array.from({ length: 8 }, () => new Thread(call).asyncJoin()))
        shouldBe(await result, 42);

    if (!WebAssembly.promising)
        return;
    const { promise, resolve } = Promise.withResolvers();
    const suspend = () => [WebAssembly.promising(instantiate(new WebAssembly.Suspending(() => promise)).callBack)(0).catch(error => error)];
    const [outcome] = new Thread(suspend).join();
    new Thread(resolve, 1).join();
    assert(await outcome instanceof ConcurrentAccessError);
});
