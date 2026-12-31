//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

const objects = Array.from({ length: 1024 }, (_, id) => id & 8 ? { id } : Symbol(id));
function keyOf(id) {
    switch (id & 7) {
    case 0: return id;
    case 1: return id + 0.5;
    case 2: return "k" + id;
    case 3: return "a key that is a good deal longer than the others " + id;
    case 4: return "\u4e16" + id;
    case 5: return BigInt(id) << 70n;
    default: return objects[id];
    }
}

// Each thread knows what its own keys have, while another keeps beginning to iterate the tables.
{
    const map = new Map([["first", 0]]), set = new Set(["first"]);
    const models = [0, 1, 2].map(() => new Array(256).fill(undefined));
    const use = (i, thread) => {
        const model = models[thread], index = Math.imul(i, 0x9e3779b1) >>> 24, key = keyOf(thread * 256 + index);
        shouldBe(map.get(key)?.i, model[index]);
        shouldBe(map.has(key), model[index] !== undefined);
        shouldBe(set.has(key), model[index] !== undefined);
        if (i % 3) {
            map.set(key, { i });
            set.add(key);
            model[index] = i;
        } else {
            shouldBe(map.delete(key), model[index] !== undefined);
            shouldBe(set.delete(key), model[index] !== undefined);
            model[index] = undefined;
        }
        return currentTier() >= requiredTier;
    };
    const iterate = i => {
        shouldBe(map.get("first"), 0);
        if (!(i & 63)) {
            assert(map.size >= 1 && set.size <= 769);
            for (const key of set) {
                shouldBe(key, "first");
                break;
            }
            for (const [key] of map) {
                shouldBe(key, "first");
                break;
            }
        }
        return currentTier() >= requiredTier;
    };
    raceOptimized(5000, use, use, use, iterate);
    const count = 1 + models.flat().filter(value => value !== undefined).length;
    shouldBe([map.size, set.size, [...map].length, [...set].length].join(), Array(4).fill(count).join());
}

// Iterations go on in order, while the table changes.
{
    const change = (map, key) => {
        if (key === 2) {
            map.delete(0);
            map.delete(3);
            map.set(0, 10);
            map.set(4, 14);
        }
    };
    const make = () => new Map([0, 1, 2, 3, 4].entries());
    raceOptimized(50, () => {
        let map = make(), seen = "";
        for (const [key, value] of map) {
            seen += value + " ";
            change(map, key);
        }
        (map = make()).forEach((value, key) => {
            seen += value + " ";
            change(map, key);
        });
        shouldBe(seen, "0 1 2 14 10 0 1 2 14 10 ");
        return currentTier() >= requiredTier;
    });
}

// The size agrees with lookups.
{
    const set = new Set([-2]), count = testLoopCount;
    for (const adds of [true, false]) {
        inParallel(3, reads => {
            for (let key = 0; !reads && key < count; ++key)
                adds ? set.add(key) : set.delete(key);
            const numberDone = () => adds ? set.size - 1 : count + 1 - set.size;
            for (let done = 0; reads && done < count;) {
                done = numberDone();
                assert(!done || set.has(done - 1) === adds);
                assert(done === count || set.has(done) !== adds || numberDone() > done);
            }
        });
    }
    raceOptimized(200, () => (shouldBe(set.size, 1), currentTier() >= requiredTier));
}
