//@ runDefault("--useReceiverInStackTrace=1")
//@ runDefault("--useReceiverInStackTrace=1", "--useJIT=0")
//@ runDefault("--useReceiverInStackTrace=1", "--collectContinuously=1", "--useJIT=0")
class Type { }
function method() { "use strict"; return new Error; }
noInline(method);

// The name that a frame has is read when the stack is.
for (const make of [() => new Type, () => ({ }), () => Object.create(null), () => [], () => new Map, () => Promise.resolve(), i => `${i}${i}`]) {
    const errors = [];
    method.displayName = "early";
    for (let i = 0; i < 20; ++i)
        errors.push(method.call(make(i)));
    edenGC();
    fullGC();
    method.displayName = "late";
    for (const error of errors) {
        if (!error.stack.startsWith("late@"))
            throw new Error(`the stack was made by a collection, with ${make}`);
    }
}
