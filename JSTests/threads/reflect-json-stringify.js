//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

const roundTrip = (...args) => JSON.parse(JSON.stringify(...args));
whileReshaping(o => checkCopy(roundTrip(o)));
whileReshaping(o => roundTrip([o, o, o]).forEach(checkCopy));
whileReshaping(o => roundTrip(["ሴ", o, o, o], null, 2).slice(1).forEach(checkCopy));
whileReshaping(o => roundTrip([{ o }, { o }, { o }]).forEach(({ o }) => checkCopy(o)));
whileReshaping(o => checkCopy(roundTrip(o, (key, value) => value)));

let array = [];
race(600, round => {
    array = [];
    for (const value of [1, 1.5, "1", [1]]) {
        for (let i = 0; i < 10; ++i)
            array[array.length] = value;
    }
    if (round & 1)
        array[array.length + 2] = 1;
    array.length = 3;
}, index => {
    for (const copy of roundTrip([{ array }, { array }, { array }], index & 1 ? undefined : (key, value) => value)) {
        for (const value of copy.array)
            assert(value === null || value == 1 || value === 1.5);
    }
});

// Threads go round a cycle from different places while it is written to.
const ring = Array.from({ length: 30 }, () => ({}));
ring.forEach((node, i) => node.next = ring[(i + 1) % ring.length]);
race(100, round => ring[round % ring.length]["k" + round % 7] = round, index => shouldThrow(() => JSON.stringify(ring[index * 9]), TypeError));

let deep = {};
for (let i = 0; i < 500; ++i)
    deep = { deep: [deep] };
const expected = JSON.stringify(deep);
inParallel(4, () => {
    for (let i = 0; i < 10; ++i)
        shouldBe(JSON.stringify(deep), expected);
});
