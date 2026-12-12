//@ runDefault("--useReceiverInStackTrace=1")
//@ runDefault("--useReceiverInStackTrace=1", "--useJIT=0")
//@ runDefault("--useReceiverInStackTrace=1", "--collectContinuously=1", "--useJIT=0")
//@ runDefault("--useReceiverInStackTrace=1", "--scribbleFreeCells=1", "--evacuateAuxiliaryBlocksAfterEveryFullCollection=1")
class Type { }
function method() { "use strict"; return new Error; }
noInline(method);

// The name that a frame has is read when the stack is.
function stacksMadeByCollection(make) {
    const errors = [];
    method.displayName = "early";
    for (let i = 0; i < 20; ++i)
        errors.push(method.call(make(i)));
    edenGC();
    fullGC();
    method.displayName = "late";
    return errors.filter(error => !error.stack.startsWith("late@")).length;
}

for (const make of [() => new Type, () => ({ }), () => [], () => new Map, () => Promise.resolve(), i => `${i}${i}`, () => Symbol(), i => (1n << 100n) + BigInt(i)]) {
    if (stacksMadeByCollection(make))
        throw new Error(`the stack was made by a collection, with ${make}`);
}

// Nothing else gives the names that these give.
for (const make of [() => Object.create(null), () => ({ alias: method }), () => Object.defineProperty({ }, "alias", { get: method }), () => Object.defineProperty({ }, "alias", { set: method })]) {
    if (!stacksMadeByCollection(make))
        throw new Error(`the receiver was replaced, with ${make}`);
}

// The properties are read from storage in a block, storage that has been moved and storage that is a precise allocation.
function withStorage(object, last) {
    for (let i = 0; i < 40; ++i)
        object["p" + i] = i;
    object.last = last;
    return object;
}
for (const make of [() => ({ }), () => new Array(4096).fill(0)]) {
    for (const last of [0, method]) {
        let receivers = Array.from({ length: 200 }, () => withStorage(make(), last)).filter((_, i) => !(i % 10));
        fullGC();
        Array.from({ length: 1000 }, () => withStorage({ }));
        fullGC();
        const made = stacksMadeByCollection(() => receivers.pop());
        if (last ? !made : made)
            throw new Error(`${made} stacks were made by a collection, with ${make}`);
    }
}
