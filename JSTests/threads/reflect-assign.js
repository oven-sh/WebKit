//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

// No addition to a shared target is lost, even when it starts empty and takes over the shape of a source.
const targets = Array.from({ length: 2000 }, () => ({}));
inParallel(4, index => {
    const a = {}, b = {};
    for (let i = 0; i < 5; ++i) {
        a[`a${index}_${i}`] = valueOf(`a${index}_${i}`);
        b[`b${index}_${i}`] = valueOf(`b${index}_${i}`);
    }
    for (const target of targets)
        index & 1 ? Object.assign(target, a, b) : Object.assign(Object.assign(target, a), b);
});
for (const target of targets) {
    shouldBe(Object.keys(target).length, 40);
    for (const key in target)
        shouldBe(target[key], valueOf(key));
}

// Opposite lock orders.
let pair = [makeReshapable(), makeReshapable()];
race(120, round => {
    pair = [makeReshapable(), makeReshapable()];
    reshape(pair[round & 1], round >> 1);
}, index => {
    const [a, b] = pair;
    checkCopy({ ...(index & 1 ? Object.assign(a, b) : Object.assign(b, a, a)) });
});

// Nothing changes once Object.freeze() has returned, and sealing does not trip over a deletion.
let victim = {}, counter = 0;
race(1500, round => {
    const object = victim = [{}, [1, 2], new Map, function () { }][round & 3];
    Object.assign(object, { a: 0, b: 0, c: 0 });
    if (round & 4)
        assert(Object.isSealed(Object.seal(object)));
    assert(Object.isFrozen(Object.freeze(object)));
    shouldBe(Object.entries(object).join(), Object.entries(object).join());
}, () => {
    const object = victim;
    Object.isFrozen(object);
    Reflect.deleteProperty(object, "b");
    try {
        Object.assign(object, { a: ++counter, b: counter, d: counter });
    } catch (error) {
        assert(error instanceof TypeError);
    }
});
