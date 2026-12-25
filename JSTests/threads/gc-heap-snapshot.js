//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

class Kept { }
class Churned { }

function count(snapshot, name) {
    const classIndex = snapshot.nodeClassNames.indexOf(name);
    let result = 0;
    for (let i = 0; i < snapshot.nodes.length; i += 4)
        result += snapshot.nodes[i + 2] === classIndex;
    return result;
}

const kept = inParallel(3, () => Array.from({ length: 100 }, () => new Kept));
const state = { snapshotsLeft: 4 };

inParallel(4, index => {
    if (index < 2) {
        for (let i = 0; i < 2; ++i) {
            try {
                shouldBe(count(generateHeapSnapshot(), "Kept"), 300);
            } finally {
                Atomics.sub(state, "snapshotsLeft", 1);
            }
        }
        return;
    }
    for (let i = 0; Atomics.load(state, "snapshotsLeft"); ++i) {
        const object = new Churned;
        object["p" + i % 50] = [i];
        kept[index - 2][i % 100].other = object;
    }
});

shouldBe(count(generateHeapSnapshot(), "Kept"), 300);
assert(JSON.parse(generateHeapSnapshotForGCDebugging()).roots.length);
