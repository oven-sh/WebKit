//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--validateDoesGC=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// One thread stores a cell of a typed array and then uses Atomics on a property. The other deletes the property and then stores the cell.
// If the first thread's value stays, the property was gone. Stores that miss the cache hold that value back.
const far = new Int32Array(1 << 23).fill(1);
const words = new Int32Array(new SharedArrayBuffer(1024));
const [cell, started, finished] = [0, 64, 128];
const box = { object: null, delay: 0 };

function waitFor(index, old) {
    for (let spins = 1, end = preciseTime() + 0.0005; Atomics.load(words, index) === old; ++spins) {
        if (!(spins & 1023) && preciseTime() > end)
            Atomics.wait(words, index, old, 0.05);
    }
}

function remove(object, delay) {
    for (let i = 0; i < delay; ++i)
        Atomics.load(words, 192);
    delete object.y;
    words[cell] = 1;
}

const deleter = new Thread(() => {
    for (let round = 0; ; ++round) {
        waitFor(started, round);
        if (!box.object)
            return;
        remove(box.object, -box.delay);
        Atomics.store(words, finished, round + 1);
    }
});

const failures = [];
let round = 0;
for (const operation of ["store(object, 'y', 11)", "add(object, 'y', 1)", "compareExchange(object, 'y', 0, 11)", "compareExchange(object, 'y', 5, 11)", "load(object, 'y')"]) {
    const use = new Function("object", "seed", "delay", `
        for (let i = 0; i < delay; ++i)
            Atomics.load(words, 224);
        const at = Math.imul(seed, 0x9e3779b1);
        ${Array.from({ length: 24 }, (_, i) => `far[at + ${i * 344069} & ${far.length - 1}] = 1;`).join("\n")}
        words[cell] = 10;
        Atomics.${operation};
        return currentTier();`);
    noInline(use);
    let objects, wrong = 0;
    for (let count = 0, end = preciseTime() + 0.08; count < 100 || preciseTime() < end; ++count, ++round) {
        if (!(count % 500)) {
            // Unlike those that machine code makes, they have no owner whom the deletion would fence.
            objects = JSON.parse(`[${Array(500).fill('{"y":0}')}]`);
            shouldReachTier(operation, () => use(objects[499], round, 1));
        }
        const object = box.object = count % 1000 < 800 ? objects[count % 500] : { y: 0 };
        Atomics.store(words, started, round + 1);
        let tier = -1;
        try {
            tier = use(object, round, box.delay);
        } catch (error) {
            assert(error instanceof TypeError);
        }
        waitFor(finished, round);
        wrong += tier >= 0 && words[cell] === 10 && !("y" in object);
        // This keeps the two threads close.
        box.delay = Math.max(-5000, Math.min(5000, box.delay + (tier < 0 ? -1 : 1) * (1 + round % 8)));
    }
    if (wrong)
        failures.push(`${operation}: ${wrong} times`);
}
box.object = null;
Atomics.store(words, started, -1);
deleter.join();
shouldBe(failures.join("\n"), "");
