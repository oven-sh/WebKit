//@ requireOptions("--useRegExpLinearEngineClock=0", "--regExpStepsPerSliceForTesting=64", "--regExpLinearEngineTimeShare=0.125")
//@ requireOptions("--regExpLinearMemoryLimit=500000")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

function sizeOfRegExps() {
    const { nodes, nodeClassNames } = generateHeapSnapshot();
    let size = 0;
    for (let i = 0; i < nodes.length; i += 4) {
        if (nodeClassNames[nodes[i + 2]] === "RegExp")
            size += nodes[i + 1];
    }
    return size;
}

// The first subject compiles what backtracking needs, so the growth is that of the non-backtracking engine.
function growthOf(action, first, second) {
    action(first);
    const before = sizeOfRegExps();
    action(second);
    return sizeOfRegExps() - before;
}

// Only a few of the searches that were abandoned keep their tables, though all the subjects are alive.
const readsFar = /a*b|a/g;
const liveSubjects = Array.from({ length: 40 }, (_, i) => "a".repeat(4000) + i);
const growthOfTables = growthOf(subjects => subjects.forEach(subject => subject.matchAll(readsFar).take(100).toArray()), ["a"], liveSubjects);
if (growthOfTables < 10000 || growthOfTables > 100000)
    throw new Error(`tables grew by ${growthOfTables} bytes`);

// Nothing tells it that backtracking has ended a match. What it has of that goes with the next collection.
const manyTexts = /<(\w+)>.*?<\/\1>/;
const tags = count => Array.from({ length: count }, (_, i) => `<t${i}>`).join("") + "</t>";
const growthOfLostMatch = growthOf(subject => manyTexts.test(subject), tags(1), tags(1000));
if (!growthOfLostMatch || growthOfLostMatch > 10000)
    throw new Error(`a match that it has lost keeps ${growthOfLostMatch} bytes`);

// Small matchers count toward the limit, and one that was emptied is built again.
const regExps = Array.from({ length: 40 }, (_, i) => new RegExp(`(?:a|c)a*b|!{1,${300 + i}}`));
const growth = growthOf(subject => {
    for (const regExp of [...regExps, regExps[0]]) {
        if (regExp.exec(subject)?.[0] !== "!!")
            throw new Error(`${regExp} did not match`);
    }
}, "!!", "a".repeat(2000) + "!!b");
if (growth < 100000 || growth > 700000)
    throw new Error(`matchers grew by ${growth} bytes`);
