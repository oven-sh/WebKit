//@ runDefault("--useDollarVM=1")
//@ runDefault("--useDollarVM=1", "--useConcurrentJIT=0")
//@ runDefault("--useDollarVM=1", "--useRegExpJIT=0")

// A match that is under way stops when the time limit of its call passes ($vm.callWithTimeLimit(), which is
// node:vm's `timeout`). Each match here takes hours, and none of them is cut short by matchLimit, which counts
// only the turns of counted groups: so the test ends only if the matcher itself looks at the VM's traps. That is
// the code of the JIT, the code that the DFG and the FTL inline for RegExp.prototype.test, and the interpreter.

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(`${what}: expected ${expected}, got ${actual}`);
}

const notFinished = { };

// Either the limit ends the match, or the matcher has a way to know the answer at once.
function answerWithinLimit(fn) {
    try {
        return $vm.callWithTimeLimit(fn, 20);
    } catch (e) {
        if (e instanceof RangeError && e.message == "timed out")
            return notFinished;
        throw e;
    }
}

// True if the limit ended it.
function stops(what, fn, answerIfFinished) {
    const answer = answerWithinLimit(fn);
    if (answer !== notFinished)
        shouldBe(JSON.stringify(answer), JSON.stringify(answerIfFinished), what);
    shouldBe($vm.hasPendingTermination(), false, `${what}: a termination is still pending`);
    return answer === notFinished;
}

const a300 = "a".repeat(300);
const a45 = "a".repeat(45);
const a60 = "a".repeat(60);
const ab45 = "ab".repeat(45);
const aMillionThenB = "a".repeat(1000000) + "b";
const bThenAMillion = "b" + "a".repeat(1000000);

// [pattern, flags, a subject that it takes hours to reject or to match, the answer of test() for it, a subject that it matches at once if there is one]
const cases = [
    // A failure goes back into a term that has matched.
    ["a*a*a*a*a*a*c", "", a300, false, "aac"],
    ["a*a*a*a*a*a*c", "i", a300, false, "AAC"],
    ["a*a*a*a*a*a*c", "u", a300 + "\u{1f600}", false, "aac"],
    ["a*a*a*a*a*a*c", "", a300 + "\u0100", false, "aac"],
    ["[ab]*[ab]*[ab]*[ab]*[ab]*[ab]*c", "", a300, false, "abc"],
    ["[^c]*[^c]*[^c]*[^c]*[^c]*[^c]*c", "u", a300 + "\u{1f600}", false, "abc"],
    ["a*?a*?a*?a*?a*?a*?c$", "", a300, false, "aac"],
    ["[ab]*?[ab]*?[ab]*?[ab]*?[ab]*?[ab]*?c$", "", a300, false, "abc"],
    ["a?".repeat(45) + "c", "", a45, false, "aac"],
    ["(a)\\1*\\1*\\1*\\1*\\1*\\1*c", "", a300, false, "aac"],
    ["(a)\\1*?\\1*?\\1*?\\1*?\\1*?\\1*?c$", "", a300, false, "aac"],
    ["(?<=c[ab]*[ab]*[ab]*[ab]*[ab]*[ab]*)d", "", a300 + "d", false, "cabd"],
    // A failure goes back into a group that has matched.
    ["(?:a|aa)".repeat(45) + "c", "", a60, false, a45 + "c"],
    ["(a|aa)".repeat(45) + "c", "", a60, false, a45 + "c"],
    ["(?:ab)?".repeat(45) + "c", "", ab45, false, "ababc"],
    ["(ab)?".repeat(45) + "c", "", ab45, false, "ababc"],
    ["(?:ab)??".repeat(45) + "c$", "", ab45, false, "ababc"],
    ["(?:a*a*a*a*a*a*c|b)+d", "", a300, false, "acbd"],
    ["(?:a*a*a*a*a*a*c|b)+?d", "", a300, false, "acbd"],
    ["(?:a*a*a*a*a*a*c|b){2}d", "", a300, false, "acbd"],
    // A counted group begins another turn, and a turn has a loop in it.
    ["(?:(?=a*b)a)*", "", aMillionThenB, true, "ab"],
    ["(?:(?=a*b)a)*c", "", aMillionThenB, false, "abc"],
    ["(?:(?=a*b)a)+?b", "", aMillionThenB, true, "ab"],
    ["(?:(?=a*b)a){1000000}", "", aMillionThenB, true, null],
    ["(?:(?!a*c)a)*", "", aMillionThenB, true, "ab"],
    // The search goes on to the next start, and the pattern has a loop in it.
    ["a+b", "", bThenAMillion, false, "ab"],
    ["[^b]+b", "", bThenAMillion, false, "ab"],
    ["a{1000}a*b", "", bThenAMillion, false, "a".repeat(1000) + "b"],
    ["a+b|a+c|a+d", "", bThenAMillion, false, "ad"],
];

for (const [source, flags, slowSubject, slowAnswer, quickSubject] of cases) {
    const what = `/${source.length > 60 ? source.slice(0, 60) + "..." : source}/${flags}`;
    const re = new RegExp(source, flags);
    stops(`${what}.test()`, () => re.test(slowSubject), slowAnswer);
    // The expression is as good as it was.
    if (quickSubject !== null)
        shouldBe(re.test(quickSubject), true, `${what} after the limit`);
    stops(`${what}.exec()`, () => re.exec(slowSubject) !== null, slowAnswer);
    if (quickSubject !== null)
        shouldBe(re.exec(quickSubject) !== null, true, `${what} after the limit`);
}

// The functions of String that make matches.
{
    const re = /a*a*a*a*a*a*c/;
    const global = /a*a*a*a*a*a*c/g;
    stops("replace", () => a300.replace(re, "x"), a300);
    stops("replaceAll", () => a300.replaceAll(global, "x"), a300);
    stops("match", () => a300.match(global), null);
    stops("matchAll", () => [...a300.matchAll(global)].length, 0);
    stops("search", () => a300.search(re), -1);
    stops("split", () => a300.split(/a*a*a*a*a*a*c/).length, 1);

    // A match that stops leaves lastIndex as it was.
    global.lastIndex = 1;
    if (stops("exec of a global expression", () => global.exec(a300), null))
        shouldBe(global.lastIndex, 1, "lastIndex after the limit");
    const sticky = /a*a*a*a*a*a*c/y;
    sticky.lastIndex = 1;
    if (stops("test of a sticky expression", () => sticky.test(a300), false))
        shouldBe(sticky.lastIndex, 1, "lastIndex after the limit");
}

// The code that the DFG and the FTL inline for test(): they inline only a small pattern.
{
    function testGreedy(subject) { return /a*a*a*c/.test(subject); }
    noInline(testGreedy);
    // A lazy character class makes the inlined code use every register that it may.
    function testLazy(subject) { return /[ab]*?[ab]*?c$/.test(subject); }
    noInline(testLazy);
    for (let i = 0; i < 200000; ++i) {
        shouldBe(testGreedy("aac"), true, "testGreedy warm-up");
        shouldBe(testGreedy("aab"), false, "testGreedy warm-up");
        shouldBe(testLazy("abc"), true, "testLazy warm-up");
        shouldBe(testLazy("abd"), false, "testLazy warm-up");
    }
    const a20000 = "a".repeat(20000);
    const aMillion = "a".repeat(1000000);
    for (let i = 0; i < 3; ++i) {
        stops("inlined greedy test()", () => testGreedy(a20000), false);
        shouldBe(testGreedy("aac"), true, "testGreedy after the limit");
        stops("inlined lazy test()", () => testLazy(aMillion), false);
        shouldBe(testLazy("abc"), true, "testLazy after the limit");
    }
}

// A counted group whose turns run out at matchLimit has an answer without the limit of time: the limit still ends the call.
{
    const re = /^(a+)+$/;
    const subject = "a".repeat(1000) + "!";
    for (let i = 0; i < 3; ++i)
        stops("/^(a+)+$/", () => re.test(subject), false);
    shouldBe(re.test("aaa"), true, "/^(a+)+$/ after the limit");
    shouldBe(re.test(subject), false, "/^(a+)+$/ without a limit");
}
