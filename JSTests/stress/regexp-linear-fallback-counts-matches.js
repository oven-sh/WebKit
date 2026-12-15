//@ requireOptions("--useRegExpLinearEngineClock=0", "--regExpStepsPerSliceForTesting=64", "--regExpLinearEngineTimeShare=0.125")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")

load("./resources/regexp-linear-counts.js", "caller relative");

function shouldBe(actual, expected) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

function matchesOf(action) {
    const { overBudget, answeredByLinearEngine, givenUp } = countsOf(action);
    return [overBudget, answeredByLinearEngine, givenUp];
}

shouldBe(matchesOf(() => /^(a+)+$/.test("aaa")), [0, 0, 0]);
shouldBe(matchesOf(() => /^(a+)+$/.test("a".repeat(1000) + "!")), [1, 1, 0]);

// With a modifier the code of an image reads the first run once, as in a pattern without ^. The second is still read from each of its ends.
shouldBe(matchesOf(() => /^\w*(?i:a)\w*x/.test("a".repeat(1000) + "!x")), [1, 1, 0]);

// The code of an image runs out of stack in this lookahead. The flat program behind it skips that, but the match has still read far.
if (jscOptions().useRegExpImageMode && jscOptions().useRegExpJIT) {
    const skipped = /(?!(?:a|\w-)*x)!|(.)/g;
    skipped.lastIndex = 1;
    shouldBe(matchesOf(() => shouldBe(skipped.exec("a".repeat(400000)), ["a", "a"]))[0], 1);
}

// These take few steps unless alternatives and fixed counts are counted.
const words = Array.from({ length: 200 }, (_, i) => `[a${String.fromCharCode(0x100 + i)}]{100}\\d`);
for (const regExp of [new RegExp(`(?:${words.join("|")})\\s*;|!`), /\w{10000}\d\s*;|!/, /a{10000}\d\s*;|!/, /(?:\wa){5000}\d|!/, /\u{1f600}{10000}\d\s*;|!/u, /[\u{1f600}\u{1f601}]{10000}\d\s*;|!/u, /[\u{1f600}\u{20000}]{10000}\d\s*;|!/u]) {
    const subject = (regExp.unicode ? "\u{1f600}" : "a").repeat(regExp.source.length > 100 ? 200 : 10100) + "!0;";
    shouldBeWithin(countsOf(() => regExp.test(subject)).slicesOfBacktracking, 100, Infinity, regExp.source.slice(0, 30));
}

function shouldTakeLinearTime(regExp, subject, index) {
    // The interpreter counts every term.
    shouldBeWithin(countsOf(() => shouldBe(regExp.exec(subject)?.index, index)).slicesOfBacktracking, 0, subject.length / (jscOptions().useRegExpJIT ? 10 : 4), regExp);
}

// A line is read once, a lookbehind reads once what the search has passed, a lookahead pays for no more than it reads, and these restarts are cheap.
shouldTakeLinearTime(/.*a.*$/, "a" + "-".repeat(1000) + "\n-a-", 1002);
shouldTakeLinearTime(/(?<=a.*)b$/, "a" + "-".repeat(1000) + "b", 1001);
shouldTakeLinearTime(/!(?<=>[^<]*)/, `>${"a".repeat(1000)}!`, 1001);
shouldTakeLinearTime(/(?=\s*\w)[b-d]\w{60}/, "b-".repeat(500) + "b".repeat(61), 1000);
shouldTakeLinearTime(/\B|a.{30}x/u, "c\u{1f600}".repeat(500) + "cc", 1501);
if (!jscOptions().useRegExpImageMode)
    shouldTakeLinearTime(/.*a(?:x?){2}!.*$/, "a!" + "-".repeat(1000) + "\n", undefined);

// An assertion between dot stars is searched for by itself, also where there are surrogate pairs to mind. Without the fallback it would be quadratic otherwise.
for (const regExp of [/.*(?=b).*/u, /.*(?<=b).*/u, /.*\b.*/v]) {
    for (const filler of ["-", "\u{1f600}"])
        shouldTakeLinearTime(regExp, filler.repeat(1000) + "\nb", 1000 * filler.length + 1);
}

// Only the first matches of a search backtrack.
const regExp = /a*b|a/g;
const [overBudget, answered, givenUp] = matchesOf(() => shouldBe("a".repeat(10000).match(regExp).length, 10000));
if (overBudget > 1000 || answered < 9000 || givenUp)
    throw new Error(`${overBudget} matches polled, ${answered} answered, ${givenUp} given up`);

// Also where a lazy run reads far, and the match is back at its start when the steps run out.
for (const regExp of [/a(?<=(?=.*)^.*?)!|a/g, /a(?<=(?=.*)^-*?a*)!|a/g])
    shouldBeWithin(countsOf(() => shouldBe(("-".repeat(40000) + "a".repeat(100)).match(regExp).length, 100)).overBudget, 1, 15, regExp);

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
