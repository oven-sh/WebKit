//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

const listings = [
    Object.keys,
    Object.values,
    Object.entries,
    Reflect.ownKeys,
    object => Object.keys({ ...object }),
    object => Object.keys(Object.assign({}, object)),
    object => Object.keys(Object.getOwnPropertyDescriptors(object)),
];

// The object has one of two properties at all times. Deleting soon makes it a dictionary.
for (const [first, second] of [["a", "b"], ["a", 0]]) {
    const object = { [first]: 1 }, proxy = new Proxy(object, { __proto__: null });
    race(3000, () => {
        object[second] = 1;
        delete object[first];
        object[first] = 1;
        delete object[second];
    }, index => {
        for (const list of listings)
            assert(list(index === 1 ? proxy : object).length, String(list));
    });
}
