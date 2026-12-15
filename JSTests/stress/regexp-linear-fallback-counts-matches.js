//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")

function countsOf(action) {
    const before = $vm.regExpLinearEngineCounts();
    action();
    const after = $vm.regExpLinearEngineCounts();
    return [after.overBudget - before.overBudget, after.answeredByLinearEngine - before.answeredByLinearEngine, after.givenUp - before.givenUp];
}

function shouldBe(actual, expected) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

shouldBe(countsOf(() => /^(a+)+$/.test("a".repeat(1000))), [0, 0, 0]);
shouldBe(countsOf(() => /^(a+)+$/.test("a".repeat(1000) + "!")), [1, 1, 0]);

// With a modifier the code of an image reads the first run once, as in a pattern without ^. The second is still read from each of its ends.
shouldBe(countsOf(() => /^\w*(?i:a)\w*x/.test("a".repeat(1000) + "!x")), [1, 1, 0]);

// The code of an image runs out of stack in this lookahead. The flat program behind it skips that, but the match has still read far.
if (jscOptions().useRegExpImageMode && jscOptions().useRegExpJIT) {
    const skipped = /(?!(?:a|\w-)*x)!|(.)/g;
    skipped.lastIndex = 1;
    shouldBe(countsOf(() => shouldBe(skipped.exec("a".repeat(400000)), ["a", "a"]))[0], 1);
}

// To read a line once is within budget.
shouldBe(countsOf(() => shouldBe(/.*a.*$/.exec("a" + "-".repeat(1000) + "\n-a-"), ["-a-"])), [0, 0, 0]);

// A match from the start keeps its steps, also where the search skips to the end of the subject.
shouldBe(countsOf(() => shouldBe(/(?<=a.*)b$/.exec("a" + "-".repeat(1000) + "b"), ["b"])), [0, 0, 0]);

// Only the first matches of a search go over budget.
const regExp = /a*b|a/g;
const [overBudget, answered, givenUp] = countsOf(() => shouldBe("a".repeat(10000).match(regExp).length, 10000));
if (overBudget > 1000 || answered < 9000 || givenUp)
    throw new Error(`${overBudget} matches over budget, ${answered} answered, ${givenUp} given up`);

// Also where a lazy run reads far, and the match is back at its start when the steps run out.
for (const regExp of [/a(?<=(?=.*)^.*?)!|a/g, /a(?<=(?=.*)^-*?a*)!|a/g]) {
    const [overBudget] = countsOf(() => shouldBe(("-".repeat(40000) + "a".repeat(100)).match(regExp).length, 100));
    if (overBudget > 15)
        throw new Error(`${regExp}: ${overBudget} matches over budget`);
}

// An assertion between dot stars is searched for by itself, also where there are surrogate pairs to mind. Without the fallback it would be quadratic otherwise.
for (const regExp of [/.*(?=b).*/u, /.*(?<=b).*/u, /.*\b.*/v]) {
    for (const filler of ["-", "\u{1f600}"])
        shouldBe(countsOf(() => shouldBe(regExp.exec(filler.repeat(1000) + "\nb"), ["b"])), [0, 0, 0]);
}

// The table of a search that was abandoned goes with its subject.
function sizeOfRegExps() {
    const { nodes, nodeClassNames } = generateHeapSnapshot();
    let size = 0;
    for (let i = 0; i < nodes.length; i += 4) {
        if (nodeClassNames[nodes[i + 2]] === "RegExp")
            size += nodes[i + 1];
    }
    return size;
}
const length = 200000;
function abandonSearch(end) {
    const subject = "a".repeat(length) + end;
    for (regExp.lastIndex = 1; regExp.lastIndex < 100;)
        regExp.exec(subject);
    return subject;
}
const kept = abandonSearch("-");
const sizeOfOne = sizeOfRegExps();
(function recurse(depth) { depth ? recurse(depth - 1) : "+=~".split("").forEach(abandonSearch); })(20);
fullGC();
const size = sizeOfRegExps();
if (sizeOfOne < length || size > 2.5 * sizeOfOne)
    throw new Error(`${sizeOfOne} bytes for one subject, ${size} bytes after the others are dead`);
shouldBe(kept.length, length + 1);
