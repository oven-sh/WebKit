//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

// All threads make the same new structures at the same time.
inParallel(4, () => {
    for (let i = 0; i < 1500; ++i) {
        const object = `{"a${i % 50}":1,"b${i}":"string ${i % 9}","c":[1,2.5,{"d${i}":null}],"e":1,"f":2,"g":3,"h":4,"i${i % 3}":5}`;
        const text = `[${object},${object}]`;
        shouldBe(JSON.stringify(JSON.parse(text)), text);
    }
});

// A reviver gives the object that is being revived to other threads.
let holder = makeReshapable(), round = 0;
const full = makeReshapable();
reshape(full, 0);
const text = JSON.stringify(full);
race(300, () => {
    const result = JSON.parse(text, function (key, value) {
        if (key)
            holder = this;
        return value;
    });
    checkCopy({ ...result });
}, () => reshape(holder, round++ & 1));

// The structure of every object with elements changes while objects with elements are being parsed.
const indexed = JSON.stringify(Array.from({ length: 50 }, () => ({ 0: 1, a: Array.from({ length: 50 }, () => [{}]), b: 2 })));
race(20, round => {
    JSON.parse(indexed);
    if (round === 10)
        Object.defineProperty(Object.prototype, 100000, { get() { } });
}, () => shouldBe(JSON.stringify(JSON.parse(indexed)), indexed));
