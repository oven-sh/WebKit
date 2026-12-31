//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// Optimized code keeps a butterfly from one read to the next, while another thread replaces it.
const rounds = Math.max(30, testLoopCount / 100 | 0);
const repeat = (length, text) => Array.from({ length }, (_, i) => text(i)).join("\n");
function replaceButterfly(array) {
    const length = array.length;
    array.length = length + 200;
    array.length = length;
}

// It is read as the shape that it had.
for (const [value, other] of [[7, 0.5], [7, "text"], [7.5, "text"]]) {
    const make = () => filled(64, value);
    const sum = optimized("a", `let sum = 0; ${repeat(32, i => `sum += Math.sin(sum) * 0 + a[${i}];`)} return sum;`, func => func(make()));
    race(rounds, make, array => {
        for (const end = preciseTime() + 2e-5; preciseTime() < end;) { }
        array[63] = other;
    }, array => shouldBe(sum(array), 32 * value));
}

// Two names of one array give no older value after a newer one, and each sees the stores through the other.
const makeCounters = () => filled(2, 0);
const countAndReplace = array => {
    for (let i = 0; i < 400; ++i) {
        replaceButterfly(array);
        ++array[1];
    }
};
const pause = `let x = p[0] + 0.5; ${repeat(30, () => "x = Math.sin(x);")}`;
const isInOrder = optimized("p, q", `${pause} return x < 2 && q[1] <= p[1];`, func => func(makeCounters(), makeCounters()));
race(rounds, makeCounters, countAndReplace, array => assert(isInOrder(array, array)));
const storeAndLoad = optimized("p, q, value", `${pause} if (x < 2) q[0] = value; return p[0];`, func => func(makeCounters(), makeCounters(), 1));
race(rounds, makeCounters, countAndReplace, (array, turn) => shouldBe(storeAndLoad(array, array, turn), turn));

// Nothing is read from a butterfly that was replaced before a collection, which does not keep its cells alive.
const makeObjects = () => [new Int32Array(1), { age: 0 }];
const readAroundAllocations = optimized("a", `const collections = a[0];
    const lists = [${repeat(30, () => "new Array(2000),")}];
    const age = collections[0];
    return [age <= a[1].age, lists];`, func => func(makeObjects()));
race(rounds / 10, makeObjects, array => {
    for (let age = 1; age < 20; ++age) {
        replaceButterfly(array);
        array[1] = { age };
        edenGC();
        array[0][0] = age;
    }
}, array => assert(readAroundAllocations(array)[0]));

// The test for a hole stays when nothing uses the element.
const hasAfterRead = optimized("a, i", "const unused = a[i]; return i in a;", func => func(filled(3, "x"), 1));
const withHole = filled(3, "x");
delete withHole[1];
shouldBe(hasAfterRead(withHole, 1), false);
