//@ requireOptions("--useJSThreads=1", "--validateCellLocks=2")
load("./resources/harness.js", "caller relative");

// Caching how an object is converted flattens the dictionaries above it, while the caller has the object or an array locked.
function makeDictionary(prototype) {
    const dictionary = Object.create(prototype);
    for (let i = 0; i < 200; ++i)
        dictionary["p" + i] = i;
    return dictionary;
}

for (const [convert, expected] of [
    [object => Object.prototype.toString.call(object), "[object Object]"],
    [object => [object].join(), "[object Object]"],
    [object => JSON.stringify([object], () => 1), "1"],
]) {
    for (let round = 0; round < 10; ++round) {
        const upper = makeDictionary(Object.prototype);
        const lower = makeDictionary(upper);
        const objects = [Object.create(lower), Object.create(upper), lower];
        inParallel(objects.length, id => shouldBe(convert(objects[id]), expected));
    }
}
