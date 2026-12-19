//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A search that does only a limited work at each place is not left to the interpreter, which would take longer. One whose ways multiply still is. Either way the matches are the same.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const length = 4000;
const a = "a".repeat(length);
const ab = "ab".repeat(length / 2);

// The text has no match but the one at its end.
for (const [regExp, text, found] of [
    [/(?:ab?){0,64}e/, a, 65],
    [/(?:ab?){0,64}e/, ab, 129],
    [/((?:a{2}){0,64})(a?)e/, a, 130],
    [/(?:aa){0,500}e/, a, 1001],
    [/(?:ab{0,3}){0,64}e/, ab, 129],
    [/(?:ab??c?){0,64}e/, ab, 129],
    [/(?:aa){3,64}?e/, a, 129],
    [/a{0,64}e/, a, 65],
    [/a{0,3000}e/, a, 3001],
    [/a{0,20}a{0,20}a{0,20}e/, a, 61],
    [/(?:a|aa){0,5}e/, a, 11],
    // Only one of the alternatives can match at a place.
    [/(?:ab?|c){0,64}e/, ab, 129],
    [/(?:a|b){0,64}e/, ab, 65],
    [/((a)|(b)|[cd]){0,64}e/, ab, 65],
    [/(?:A|b){0,64}e/i, ab, 65],
    [/(?:[a-c]x?|[^a-e]){0,64}e/, ab, 65],
    [/(?:a|\u{1f600}|\p{Nd}){0,64}e/u, a, 65],
    [/(?:[ab]x|[bc]y){0,64}e/, "axby".repeat(length / 4), 129],
    [/(?:jan|jun|jul|j){0,40}e/, "junjanj".repeat(500), 93],
    // Several of them may, or one takes nothing.
    [/(?:a|){3,20}e/, a, 21],
    [/(?:(?:a|){0,4}b?){0,9}e/, a, 37],
    [/(?:a|b|){0,20}e/, ab, 21],
    [/(?:ab|a[bc]c?){0,11}e/, ab, 23],
    [/(?:[ab]c?|[bc]){0,11}e/, ab, 12],
    [/(?:[ab]b|[ba]a?){0,11}e/, ab, 23],
    [/(?:a|A){0,11}e/i, a, 12],
    [/(?:a|){0,20}e/, a, 21],
    [/(?:|b|a){0,20}e/, ab, 21],
    // The ways multiply.
    [/(?:ab?a?){0,11}e/, a, 23],
    [/(a{0,2}){0,8}b/, a, 17],
    [/(?:a|a){0,11}b/, a, 12],
    [/(?:a|aa){0,11}e/, a, 23],
    [/((a{0,2}){0,2}){0,4}b/, a, 17],
    [/(?:(?:a|aa){0,3}c?){0,3}e/, a, 19],
]) {
    const end = regExp.source.at(-1);
    const subject = text + end;
    for (let i = 0; i < 3; ++i) {
        shouldBe(regExp.exec(text), null, `${regExp} without a match, search ${i}`);
        const match = regExp.exec(subject);
        shouldBe(match.index, subject.length - found, `index of ${regExp}, search ${i}`);
        shouldBe(match[0].length, found, `length of ${regExp}, search ${i}`);
        shouldBe(regExp.test(text), false, `test() of ${regExp} without a match, search ${i}`);
        shouldBe(regExp.test(subject), true, `test() of ${regExp}, search ${i}`);
    }
    shouldBe((subject + "\n").repeat(3).match(new RegExp(regExp.source, "g")).length, 3, `match() of ${regExp}`);
}

// Where the number of steps is not known, nothing changes.
shouldBe(/(a{0,9})\1e/.exec(a + "e").index, length - 18, "back reference");
shouldBe(/(?=(?:a|aa){0,8}e)a/.exec(a + "e").index, length - 16, "lookahead");
shouldBe(/(?<=a{0,9})e/.exec(a + "e").index, length, "lookbehind");

// Limits whose products don't fit a word of 64 bits. The estimate stops at its greatest number.
for (const limit of [2, 65535, 65536, 2147483647, 2147483648, 4294967294]) {
    const n = `{0,${limit}}`;
    for (const [source, found] of [
        [`(?:ab?)${n}e`, 2],
        [`(?:(?:ab?)${n}c?)${n}e`, 2],
        [`(?:(?:(?:ab?)${n}c?)${n}d?)${n}e`, 2],
        [`(?:a${n}b${n})${n}e`, 2],
        [`(?:a|b|ab)${n}e`, 2],
        [`(?:(?:a|b)${n}|c${n})${n}e`, 2],
        [`(?:a{1,${limit}}b?){1,${limit}}e`, 2],
    ]) {
        const regExp = new RegExp(source);
        shouldBe(regExp.exec("xae").index, 1, `index of ${regExp}`);
        shouldBe(regExp.exec("xae")[0].length, found, `length of ${regExp}`);
        shouldBe(regExp.exec("xaabxabx"), null, `${regExp} without a match`);
    }
}

// Which of them are left to the interpreter. Undefined where compiled code never counts.
const matchesLeft = regExp => $vm.regExpMatchesBehindReadLimit(regExp);
if (matchesLeft(/a/) !== undefined && !jscOptions().useExecutableAllocationFuzz) {
    const long = "a".repeat(20000);
    for (const regExp of [/(?:ab?){0,64}e/, /(?:ab{0,3}){0,64}e/, /(?:ab??c?){0,64}e/, /((?:a{2}){0,64})(a?)e/, /(?:aa){0,500}e/, /(?:a|aa){0,5}e/, /(?:ab?|c){0,64}e/, /(?:a|b){0,64}e/, /(?:b|c|a|d){0,64}e/, /(?:A|b){0,64}e/i, /(?:a|\u{1f600}){0,64}e/u]) {
        shouldBe(regExp.exec(long), null, `${regExp} in a long text`);
        shouldBe(matchesLeft(regExp), 0, `matches of ${regExp} that are left`);
    }
    for (const [regExp, text] of [[/(?:[ab]x|[bc]y){0,64}e/, "axby"], [/(?:jan|jun|jul|feb){0,64}e/, "junjan"], [/(?:a|){0,60}e/, "a"], [/(?:|b|a){0,60}e/, "ab"]]) {
        shouldBe(regExp.exec(text.repeat(5000)), null, `${regExp} in a long text`);
        shouldBe(matchesLeft(regExp), 0, `matches of ${regExp} that are left`);
    }
    for (const regExp of [/(?:ab?a?){0,11}e/, /a{0,3000}e/, /(a{0,2}){0,8}e/, /(?:a|a){0,11}e/, /(?:a|aa){0,11}e/, /((a{0,2}){0,2}){0,4}e/]) {
        shouldBe(regExp.exec(long), null, `${regExp} in a long text`);
        shouldBe(matchesLeft(regExp) > 0, true, `${regExp} is left`);
    }
    // A search at one place never reads so much. One that also begins elsewhere does.
    const lines = ("a".repeat(50) + "\n").repeat(2000);
    for (const regExp of [/^(?:a|aa){0,11}e/, /^(?:(?:a|aa){0,11}e|b)/, /(?:a|aa){0,11}e/y]) {
        shouldBe(regExp.exec(long), null, `${regExp} in a long text`);
        shouldBe(matchesLeft(regExp), 0, `matches of ${regExp} that are left`);
    }
    for (const regExp of [/^b|(?:a|aa){0,11}e/, /^(?:a|aa){0,11}e/m]) {
        shouldBe(regExp.exec(lines), null, `${regExp} in many lines`);
        shouldBe(matchesLeft(regExp) > 0, true, `${regExp} is left`);
    }
}
