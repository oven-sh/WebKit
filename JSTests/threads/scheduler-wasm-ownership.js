//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--useWasmFastMemory=0")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

// Every Thread here has the same VM.
const module = new WebAssembly.Module(wasmBytes.own);
const instantiate = (callback = x => x + 1) => new WebAssembly.Instance(module, { env: { callback } }).exports;
const refuses = func => shouldThrow(func, ConcurrentAccessError);

// Preempted code keeps the address of its memory, which growing would free.
// (import "" "m" (memory 1)) (func (export "f") (loop (i32.store (i32.const 0) (i32.const 1)) (br_if 0 (i32.eqz (i32.atomic.load (i32.const 8))))))
const spins = new WebAssembly.Module(Uint8Array.fromHex("0061736d0100000001040160000002070100016d02000103020100070501016600000a170115000340410041013602004108fe100200450d000b0b"));
new Thread(() => {
    const memory = new WebAssembly.Memory({ initial: 1, maximum: 16 });
    const cells = new Int32Array(memory.toResizableBuffer());
    const grower = new Thread(() => {
        while (!cells[0]);
        try {
            refuses(() => memory.grow(0));
            refuses(() => memory.grow(1));
            refuses(() => cells.buffer.resize(2 << 16));
        } finally {
            cells[2] = 1;
        }
    });
    new WebAssembly.Instance(spins, { "": { m: memory } }).exports.f();
    grower.join();
    shouldBe(memory.grow(1), 1);
}).join();

function refusesAllOf(other, callAnswer) {
    refuses(callAnswer);
    refuses(() => Reflect.apply(other.answer, null, []));
    refuses(() => +{ valueOf: other.answer });
    refuses(() => other.table.grow(1));
    refuses(() => other.table.set(0, null));
    refuses(() => other.memory.grow(1));
    refuses(() => instantiate(other.callBack));

    const own = instantiate();
    const importer = new WebAssembly.Module(wasmBytes.importer);
    new WebAssembly.Instance(importer, { env: own });
    refuses(() => new WebAssembly.Instance(importer, { env: { ...own, table: other.table } }));
    refuses(() => new WebAssembly.Instance(importer, { env: { ...own, memory: other.memory } }));

    const { answer } = instantiate();
    for (let i = 0; i < 100; ++i) {
        shouldBe(answer(), 42);
        refuses(callAnswer);
    }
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

const ofEnded = new Thread(() => {
    const exports = instantiate();
    const callAnswer = () => exports.answer();
    for (let i = 0; i < 1000; ++i)
        shouldBe(callAnswer(), 42);
    new Thread(refusesAllOf, exports, callAnswer).join();
    shouldBe(callAnswer(), 42);
    return exports;
}).join();
new Thread(refusesAllOf, ofEnded, ofEnded.answer).join();

asyncTest(async () => {
    await shouldReject(new Thread(() => Promise.resolve().then(ofEnded.answer)).asyncJoin(), ConcurrentAccessError);

    const answers = Array.from({ length: 20 }, () => new Thread(async () => {
        const { instance } = await WebAssembly.instantiate(wasmBytes.own, { env: { callback: x => x } });
        return instance.exports.answer();
    }).asyncJoin());
    for (const answer of answers)
        shouldBe(await answer, 42);

    if (!WebAssembly.promising)
        return;
    const suspendOn = promise => WebAssembly.promising(instantiate(new WebAssembly.Suspending(() => promise)).callBack)(0);
    shouldBe(await new Thread(() => suspendOn(new Thread(() => 7).asyncJoin())).asyncJoin(), 7);
    await shouldReject(new Thread(() => {
        const { promise, resolve } = Promise.withResolvers();
        const outcome = suspendOn(promise);
        new Thread(resolve, 1).join();
        return outcome;
    }).asyncJoin(), ConcurrentAccessError);
});
