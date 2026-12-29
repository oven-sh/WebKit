//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--contendedWritesToStripeMap=1", "--pauseFactorAfterSettlingMap=0")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// With these options any deletion stripes a table, and whatever takes its lock settles it.
const objects = Array.from({ length: 1024 }, (_, id) => id & 8 ? { id } : Symbol(id));
function keyOf(id) {
    switch (id & 7) {
    case 0: return id;
    case 1: return id + 0.5;
    case 2: return "k" + id;
    case 3: return "a key that is too long to stand beside its entry " + id;
    case 4: return "\u4e16" + id;
    case 5: return BigInt(id) << 70n;
    default: return objects[id];
    }
}

// Each thread knows what its own keys have, while another keeps settling the tables.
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
    const settle = i => {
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
    raceOptimized(5000, use, use, use, settle);
    const count = 1 + models.flat().filter(value => value !== undefined).length;
    shouldBe([map.size, set.size, [...map].length, [...set].length].join(), Array(4).fill(count).join());
}

// Iterations go on in order, whether they began before the table was striped or meanwhile.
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
    raceOptimized(50, i => {
        let map = make(), seen = "";
        if (i & 1)
            map.delete(5);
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

// Lookups and changes leave it striped.
{
    const map = new Map([[0, 0]]);
    const step = i => {
        map.set(i & 63, i);
        shouldBe(map.get(i & 63), i);
        shouldBe(map.delete(64), false);
        return currentTier() >= requiredTier;
    };
    raceOptimized(200, step);
    if (jscOptions().useJSThreadsJIT && jscOptions().useJIT)
        assert(generateHeapSnapshot().nodeClassNames.includes("StripedTable"), "it is not striped");
    shouldBe(map.has(0), true);
}

// Keys that are ropes, in tables that are striped and settled by turns.
{
    const digits = Array.from({ length: 200 }, (_, i) => 100 + i).join("");
    const texts = [digits, [digits, "\u4e16"].join(""), digits.replaceAll("1", "\u4e16")];
    const slice = (text, id) => texts[text].slice(3 * id, 3 * id + 6 + id);
    const map = new Map, set = new Set;
    for (let id = 0; id < 64; id += 2) {
        for (const text of [0, 2]) {
            map.set(slice(text, id), id);
            set.add(slice(text, id));
        }
    }
    const find = i => {
        const id = i & 63, text = i % 3, expected = id & 1 ? undefined : id, key = slice(text, id);
        shouldBe(map.get(key), expected);
        shouldBe(set.has(slice(text, id)), !(id & 1));
        shouldBe(map.get(key.slice(0, 3) + key.slice(3)), expected);
        shouldBe(map.get(key.toLowerCase()), expected);
        return currentTier() >= requiredTier;
    };
    raceOptimized(5000, find, find, i => {
        const table = i & 2 ? map : set;
        i & 1 ? table.keys().next() : table.delete(0);
        return currentTier() >= requiredTier;
    });

    // Only the DFG resolves a substring for stripes.
    if (jscOptions().useJSThreadsJIT && jscOptions().useJIT) {
        raceOptimized(200, () => {
            map.delete(0);
            const key = slice(0, 40), tier = currentTier();
            shouldBe(map.get(key), 40);
            return tier >= requiredTier && (tier === 2 || isRope(key));
        });
    }
}
