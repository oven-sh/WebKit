//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// A helper is a generator: a thread that finds it running gets a TypeError, and nothing is produced twice.
function retrying(func) {
    for (;;) {
        try {
            return func();
        } catch (error) {
            assert(error instanceof TypeError, error);
        }
    }
}

const keys = Array.from({ length: 1000 }, (_, i) => i);
for (const helperOf of [
    source => source.map(key => key),
    source => source.filter(() => true).take(keys.length).drop(0),
    source => source.flatMap(key => [key]),
    source => Iterator.concat(source),
    source => Iterator.from({ next: () => source.next() }),
]) {
    const helper = helperOf(new Set(keys).values());
    const parts = inParallel(3, () => {
        const part = [];
        for (let result; !(result = retrying(() => helper.next())).done;)
            part.push(result.value);
        return part;
    });
    shouldBe(parts.flat().sort((a, b) => a - b).join(), keys.join());
}

// The source is closed once.
const sources = keys.map(() => ({
    __proto__: Iterator.prototype,
    closed: 0,
    next: () => ({ }),
    return() {
        Atomics.add(this, "closed", 1);
        return { };
    },
}));
const helpers = sources.map(source => source.map(value => value));
inParallel(3, thread => {
    for (const helper of helpers)
        retrying(() => thread ? helper.return() : helper.next());
});
for (const source of sources)
    shouldBe(source.closed, 1);
