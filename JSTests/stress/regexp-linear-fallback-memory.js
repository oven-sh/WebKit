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

// Restarts inside surrogate pairs build no automaton for a pattern that needs no budget.
const bounded = /\B|a.{30}x/u;
growth = growthOf(subject => bounded.test(subject), "c\u{1f600}c", "c\u{1f600}".repeat(500) + "c");
if (growth > 2000)
    throw new Error(`restarts grew by ${growth} bytes`);

// The lookahead leaves a debt of the long subject's length. The short one still gets to the automaton with captures, which grows.
const indebted = /(?:a|c)a*b|(xy!)|x(?=[^]*zz)y/;
indebted.test("a".repeat(2000) + "-xy!b");
indebted.test("a".repeat(100) + "-xy!b" + " ".repeat(3000000));
if (!growthOf(subject => indebted.exec(subject), "xy!", "a".repeat(200) + "-xy!b"))
    throw new Error("a short subject paid for a long one");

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
