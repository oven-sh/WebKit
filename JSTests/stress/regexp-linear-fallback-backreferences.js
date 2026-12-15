//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("forced", "--forceRegExpLinearEngine=1")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Backtracking alone either reaches Yarr::matchLimit on these and reports no match, or does not finish.

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

function check(regExp, subject, expected) {
    shouldBe(regExp.exec(subject), expected, regExp);
    shouldBe(regExp.test(subject), !!expected, regExp);
}

const a = "a".repeat(60);
check(/(a+)+b|(!)\2/, a + "!!", ["!!", undefined, "!"]);
// Only the reference fails, so no branch can be ruled out beforehand.
check(/(["'])(?:a+)+\1|!/, `"${a}'!`, ["!", undefined]);
check(/(["'])(?:(?!\1)a+)+\1|!/, `"${a}'!`, ["!", undefined]);
check(new RegExp(`^(a)${"\\1*".repeat(30)}\\d|!`), a + "!", ["!", undefined]);
check(new RegExp(`^(a)${"\\1*?".repeat(30)}\\d|!`), a + "!", ["!", undefined]);

check(/(?:a+)+b|(k)\1/iu, a + "k\u{212a}", ["k\u{212a}", "k"]);
check(/(?:a+)+b|(k)\1|!/i, a + "k\u{212a}!", ["!", undefined]);
check(/(?:a+)+b|(?<=\1(x+))!/, a + "xxxxx!", ["!", "xx"]);
check(/(?:a+)+b|(?=(x+))\1x|!/, a + "xxx!", ["!", undefined]);
check(/(?:a+)+b|(\ud83d)\1|!/u, a + "\ud83d\u{1f600}!", ["!", undefined]);
check(/(?:a+)+b|(?:(?<n>x)|(?<n>y))+\k<n>/, a + "xyyx", ["xyy", undefined, "y"]);
check(/(?:a+)+b|(?:(?<n>x)|(?<n>y))z\k<n>$/, a + "yzy", ["yzy", undefined, "y"]);
shouldBe(/(?:a+)+b|(?:(?<n>x)|(?<n>y))\k<n>/.exec(a + "xyy").groups.n, "y", "duplicate names");

// Only the forced engine gets these. The table has 64 positions to a word, and a reference can end in another one.
for (let length = 0; length < 130; ++length)
    check(/(ab)\1c+$/, "-".repeat(length) + "abab" + "c".repeat(70), ["abab" + "c".repeat(70), "ab"]);
check(/(a)(?!b\1)b./, "abac abx", ["abx", "a"]);
// The second way to the same place has the same characters in other groups.
check(/^(?:(a)(bc)|(ab)(c))d*(?:\1\2x|\3\4!)/, "abcddabc!", ["abcddabc!", undefined, undefined, "ab", "c"]);
// A lookbehind and what is behind it come to the same place.
check(/()(?<=\1a*)b*/, "", ["", ""]);
// The only reference is in a lookahead that fails wherever it is, but what the lookbehind captures still cannot wait for the end of the match.
check(/(?<=(x)a*)!(?:(?!\w*|\1)b)?/, "xaa!", ["!", "x"]);
// What the first search has learned of empty iterations holds for the second.
const repeated = /((a?\1?)*){2,}\1/g;
for (let i = 0; i < 2; ++i) {
    repeated.lastIndex = 1;
    shouldBe(repeated.exec("cac"), ["a", "", undefined], "repeated search");
}
