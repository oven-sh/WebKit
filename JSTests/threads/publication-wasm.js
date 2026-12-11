//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--verifyPublication=2", "--useConcurrentJIT=0", "--thresholdForBBQOptimizeAfterWarmUp=100", "--thresholdForOMGOptimizeAfterWarmUp=3000")
load("./resources/harness.js", "caller relative");

const [externref, anyref, gc] = [0x6f, 0x6e, 0xfb];
const [struct, array, makes, stores] = [0, 1, 2, 3];
const holderAs = type => [0x20, 0, gc, 0x17, type];
const value = [0x20, 1];
const i32 = number => [0x41, number];
const functions = {
    newStruct: [makes, gc, 0x01, struct],
    newArray: [makes, i32(4), gc, 0x07, array],
    structSet: [stores, holderAs(struct), value, gc, 0x05, struct, 0],
    arraySet: [stores, holderAs(array), i32(1), value, gc, 0x0e, array],
    arrayFill: [stores, holderAs(array), i32(0), value, i32(4), gc, 0x10, array],
    arrayCopy: [stores, holderAs(array), i32(0), value, i32(4), gc, 0x06, array, i32(0), i32(4), gc, 0x11, array, array],
    globalSet: [stores, value, 0x24, 0],
};

const sized = (...parts) => (bytes => [bytes.length & 0x7f | 0x80, bytes.length >> 7, ...bytes])(parts.flat(Infinity));
const text = string => sized([...string].map(character => character.charCodeAt(0)));
const section = (id, items) => [id, ...sized(items.length, items)];
const module = new WebAssembly.Module(new Uint8Array([
    0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, [[0x5f, 1, externref, 1], [0x5e, externref, 1], [0x60, 0, 1, anyref], [0x60, 2, anyref, externref, 0]]),
    ...section(2, [[text("env"), text("global"), 3, externref, 1]]),
    ...section(3, Object.values(functions).map(([type]) => type)),
    ...section(7, Object.keys(functions).map((name, index) => [text(name), 0, index])),
    ...section(10, Object.values(functions).map(([, ...code]) => sized(0, code, 0x0b))),
]));

const env = { global: new WebAssembly.Global({ value: "externref", mutable: true }) };
const instantiate = () => new WebAssembly.Instance(module, { env }).exports;
const { newStruct, newArray } = instantiate();
const holders = { structSet: newStruct(), arraySet: newArray(), arrayFill: newArray(), arrayCopy: newArray(), globalSet: null };

new Thread(() => {
    const exports = instantiate();
    // Enough for each tier in turn.
    for (const calls of [2, 50, 20000]) {
        for (const [name, holder] of Object.entries(holders)) {
            const own = name === "structSet" ? exports.newStruct() : exports.newArray();
            for (let i = 0; i < calls; ++i) {
                exports[name](own, { i });
                exports[name](holder, i);
                exports[name](holder, { inner: { i } });
            }
            if (holder)
                shouldThrow(() => exports[name](null, { }), WebAssembly.RuntimeError);
        }
        fullGC();
    }
}).join();
shouldBe(env.global.value.inner.i, 19999);
