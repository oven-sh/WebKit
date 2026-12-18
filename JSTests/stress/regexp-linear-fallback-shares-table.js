//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("forced", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0")
//@ run("sampled-often", "--useRegExpJIT=0", "--useRegExpFlatProgram=0", "--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=0.1", "--useRegExpSampleTimer=0")
//@ run("sampled-often-evicted", "--useRegExpJIT=0", "--useRegExpFlatProgram=0", "--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=0.1", "--useRegExpSampleTimer=0", "--regExpLinearMemoryLimit=0")
//@ run("evicted", "--regExpLinearMemoryLimit=0")
//@ run("forced-small-memory", "--forceRegExpLinearEngine=1", "--regExpLinearMemoryLimit=1000")

// The matches of a search share a table of its subject. It must answer for no other.

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

const count = 1000;
const run = "a".repeat(count);
const regExp = /a*b|(a)/g;
function endOfMatch(subject, start) {
    regExp.lastIndex = start;
    return (start & 1 ? regExp.test(subject) : regExp.exec(subject)) ? regExp.lastIndex : -1;
}

// More subjects of one length than there are tables, in both widths.
const subjects = ["-", "b", "あ", "+", "=", "~", "b", "!"].map(end => run + end);
for (const searches of [2, 3, subjects.length]) {
    for (let start = 0; start < 100; ++start) {
        for (const subject of subjects.slice(0, searches))
            shouldBe(endOfMatch(subject, start), subject.endsWith("b") ? count + 1 : start + 1, `interleaved from ${start}`);
    }
}

// A new string where the subject of an abandoned search was.
for (const end of "-b-b") {
    (function() {
        const subject = run + end;
        for (let start = 0; start < 100; ++start)
            shouldBe(endOfMatch(subject, start), end === "b" ? count + 1 : start + 1, `after a collection from ${start}`);
    })();
    fullGC();
}

shouldBe(run.replace(regExp, () => "aab-a".replace(regExp, "[$1]")), "[]-[a]".repeat(count), "nested");
shouldBe("123".repeat(count).replace(/\B(?=(\d{3})+(?!\d))/g, "[$1]"), "123[123]".repeat(count - 1) + "123", "captures of a lookahead");
shouldBe(`x${run}`.replace(/(?<=(x)(a*))a/g, (_, x, before) => x + before.length), "x" + Array.from(run, (_, i) => "x" + i).join(""), "captures of a lookbehind");
// The table has 64 positions to a word. A lookahead that comes to where an earlier one has been ends as that did, if it goes on the same way.
for (let length = 1; length < 130; ++length)
    shouldBe(`${"a".repeat(length)}y${"b".repeat(62)}`.replace(/a(?=a*(y))/g, "$1"), "y".repeat(length + 1) + "b".repeat(62), `captures ${length} before the end`);
shouldBe(`${"ab".repeat(50)}${"a".repeat(90)}y`.replace(/(?=ba*(y)|a[ab]*(y))./g, (_, first) => first ? 1 : 2), `${"2b".repeat(49)}21${"2".repeat(90)}y`, "captures of two alternatives");

shouldBe(/(?:(?:x?|y?){40}|(a))*b/.exec("aab"), ["aab", "a"], "an iteration with 2^40 ways to be empty, which are all live");
// These paths have been in more places than a small memory holds. They still have to meet.
const longRun = run.repeat(5);
for (const [lookaround, lengthAt] of [[/(?<=(.*)a{0,8})a/g, i => Math.max(i - 8, 0)], [/(?=(.{1,8})*$)a/g, i => (longRun.length - i - 1) % 8 + 1]]) {
    const before = $vm.regExpLinearEngineCounts().stepsOfLinearEngine;
    shouldBe(Array.from(longRun.matchAll(lookaround), match => match[1].length), Array.from(longRun, (_, i) => lengthAt(i)), lookaround);
    const steps = ($vm.regExpLinearEngineCounts().stepsOfLinearEngine - before) / longRun.length;
    if (steps > 2000)
        throw new Error(`${lookaround} took ${steps} steps for each match`);
}

shouldBe(/(([^]|)[^]*?\2\B)+/.exec("ééa"), ["é", "é", ""], "backreferences that forget in the middle of a match");

// Two searches take the memory from each other.
const other = /b*c|(b)/g;
const otherSubject = "b".repeat(count) + "-";
for (let i = regExp.lastIndex = 0; i < count; ++i)
    shouldBe([regExp.exec(run)[1], regExp.lastIndex, other.exec(otherSubject)[1], other.lastIndex], ["a", i + 1, "b", i + 1], "alternating searches");

shouldBe("word ".repeat(count).match(/(\w+\s?)+:|\w+/g).length, count, "every match is slow");
