//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

function names(object) {
    const result = [];
    for (const key in object)
        result.push(key);
    return result.join();
}

function read(object) {
    const seen = new Set;
    for (const key in object) {
        const value = object[key];
        assert(value === undefined || value === valueOf(key));
        assert(!seen.has(key));
        seen.add(key);
    }
    assert(seen.has("first") && seen.has("second"));
}
whileReshaping(read);
whileReshaping(o => read(Object.create(o)));
whileReshaping(object => {
    for (const key in object)
        object[key] = valueOf(key);
    checkCopy({ ...object });
});

// Readers do not leave stale names in the cache.
let object = {};
race(200, round => {
    const prototype = {};
    object = Object.create(round & 1 ? prototype : Object.create(prototype));
    object.own = 1;
    let expected = "own";
    for (let i = 0; i < 12; ++i) {
        const key = round & 2 ? `p${i}` : `p${round}_${i}`;
        prototype[key] = 1;
        shouldBe(names(object), expected += "," + key);
    }
}, () => names(object));

// Objects with one structure and different prototypes.
function make(key) {
    function Class() { this.own = 1; }
    Class.prototype[key] = 1;
    return new Class;
}
for (let i = 0; i < 50; ++i)
    make("warm");
const instances = [0, 1, 2, 3].map(i => make("p" + i));
inParallel(4, index => {
    for (let i = 0; i < 2000; ++i)
        shouldBe(names(instances[index]), "own,p" + index);
});
