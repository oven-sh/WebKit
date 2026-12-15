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

// A lookbehind reads once what the search has passed, a lookahead pays for no more than it reads, and these restarts are cheap.
const cheap = [
    [/!(?<=>[^<]*)/, n => `>${"a".repeat(n)}!`],
    [/(?=\s*\w)[b-d]\w{60}/, n => "b-".repeat(n) + "b".repeat(61)],
    [/\B|a.{30}x/u, n => "c\u{1f600}".repeat(n) + "cc"],
];
if (growthOf(n => cheap.forEach(([regExp, subjectOf]) => regExp.test(subjectOf(n))), 1, 5000))
    throw new Error("a cheap search was over budget");

// Only a few of the searches that were abandoned keep their tables, though all the subjects are alive.
const readsFar = /a*b|a/g;
const liveSubjects = Array.from({ length: 40 }, (_, i) => "a".repeat(4000) + i);
const growthOfTables = growthOf(subjects => subjects.forEach(subject => subject.matchAll(readsFar).take(20).toArray()), ["a"], liveSubjects);
if (growthOfTables < 10000 || growthOfTables > 100000)
    throw new Error(`tables grew by ${growthOfTables} bytes`);

// These take few steps unless alternatives and fixed counts are counted.
const words = Array.from({ length: 200 }, (_, i) => `[a${String.fromCharCode(0x100 + i)}]{40}\\d`);
for (const regExp of [new RegExp(`(?:${words.join("|")})\\s*;|!`), /\w{1000}\d\s*;|!/, /a{1000}\d\s*;|!/, /(?:\wa){500}\d|!/, /\u{1f600}{1000}\d\s*;|!/u, /[\u{1f600}\u{1f601}]{1000}\d\s*;|!/u, /[\u{1f600}\u{20000}]{1000}\d\s*;|!/u]) {
    if (!growthOf(subject => regExp.test(subject), "!", (regExp.unicode ? "\u{1f600}" : "a").repeat(1500) + "!0;"))
        throw new Error(`${regExp.source.slice(0, 20)} stayed within its budget`);
}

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
