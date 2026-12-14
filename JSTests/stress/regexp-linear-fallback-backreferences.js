//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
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
shouldBe(/(?:a+)+b|(?:(?<n>x)|(?<n>y))\k<n>/.exec(a + "xyy").groups.n, "y", "duplicate names");
