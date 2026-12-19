//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// The structure IDs of one round are used again by the next, for other layouts.
const readOwn = object => object.own;
const readInherited = object => object.inherited;
const write = (object, value) => { object.own = value; };

function pad(object, count) {
    while (count--)
        object["padding" + count] = "padding";
    return object;
}

inParallel(3, index => {
    for (let round = 0; round < 12; ++round) {
        for (let i = 0; i < 100; ++i) {
            const prototype = pad({}, (round + i) % 5);
            prototype.inherited = i;
            const objects = [0, 1].map(extra => pad(Object.create(prototype), (round * i) % 3 + extra));
            for (let value = 0; value < 3; ++value) {
                for (const object of objects) {
                    write(object, value);
                    shouldBe(Reflect.get(object, "own"), value);
                    shouldBe(readOwn(object), value);
                    shouldBe(readInherited(object), i);
                }
            }
        }
        if (round % 3 === index)
            (round & 1 ? fullGC : edenGC)();
    }
});
