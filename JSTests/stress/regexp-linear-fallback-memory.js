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

// A lookbehind that reads once what is in front of the start is within its budget.
const lookbehind = /!(?<=>[^<]*)/g;
let growth = growthOf(subject => {
    lookbehind.lastIndex = subject.length - 1;
    if (!lookbehind.test(subject))
        throw new Error("lookbehind did not match");
}, ">a!", ">" + "a".repeat(20000) + "!");
if (growth)
    throw new Error(`lookbehind grew by ${growth} bytes`);

// Small matchers count toward the limit, and one that was emptied is built again.
const regExps = Array.from({ length: 40 }, (_, i) => new RegExp(`(?:a|c)a*b|!{1,${300 + i}}`));
growth = growthOf(subject => {
    for (const regExp of [...regExps, regExps[0]]) {
        if (regExp.exec(subject)?.[0] !== "!!")
            throw new Error(`${regExp} did not match`);
    }
}, "!!", "a".repeat(2000) + "!!b");
if (growth < 100000 || growth > 700000)
    throw new Error(`matchers grew by ${growth} bytes`);
