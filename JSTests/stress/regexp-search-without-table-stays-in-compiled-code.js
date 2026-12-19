//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// Compiled code leaves a long search to the interpreter. Where the interpreter has no table for the pattern the search would be made again from the start, so it stays in the code.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const length = 3000;
const a = "a".repeat(length);
const nested = "(?:".repeat(70) + "a" + ")".repeat(70) + "[^;]*;";

const kept = [/(?:(?<n>a)|(?<n>b))[^;]*;/, /[\q{ab|a}]c?[^;]*;/v, new RegExp(nested.replaceAll("(?:", "(?:b|"))];
// The interpreter has a table for this one, but compiled code reads a run in a lookbehind so much faster that it goes on for longer.
const keptForLonger = [/(?<=a+)a[^;]*;|a[^;]*;/];
const left = [/(?:(?<n>a)|(?<m>b))[^;]*;/, /[ab]c?[^;]*;/v, /(?<!b)a[^;]*;/];
for (const regExp of [...kept, ...keptForLonger, ...left]) {
    for (let i = 0; i < 3; ++i) {
        shouldBe(regExp.exec(a), null, `${regExp} without a match, search ${i}`);
        shouldBe(regExp.test(a), false, `test() of ${regExp} without a match, search ${i}`);
        const match = regExp.exec("--" + a + ";" + a);
        shouldBe(match.index, 2, `index of ${regExp}, search ${i}`);
        shouldBe(match[0].length, length + 1, `length of ${regExp}, search ${i}`);
    }
}
shouldBe(/(?:(?<n>a)|(?<n>b))[^;]*;/.exec(a + "\nb;").groups.n, "a", "the group of the first alternative");

// Undefined where compiled code never counts.
const matchesLeft = regExp => $vm.regExpMatchesBehindReadLimit(regExp);
if (matchesLeft(/a/) !== undefined && !jscOptions().useExecutableAllocationFuzz) {
    for (const regExp of [...kept, ...keptForLonger])
        shouldBe(matchesLeft(regExp), 0, `matches of ${regExp} that are left`);
    for (const regExp of left)
        shouldBe(matchesLeft(regExp) > 0, true, `${regExp} is left`);
}
