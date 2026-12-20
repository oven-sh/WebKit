//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// Each attempt before the one that matches goes back over places from which the search has failed before. The search has turns left for all of them, so it gets to the match.
const stretch = "a".repeat(60) + "\u{1F600}";

function shouldBe(actual, expected, label) {
    if (actual !== expected)
        throw new Error(label + ": " + actual + " instead of " + expected);
}

for (const [most, length, index, matched] of [
    [300, 4000, 3674, 357],
    [300, 20000, 19670, 357],
    [64, 10000, 9928, 117],
]) {
    const regExp = new RegExp("(?:.|ab){1," + most + "}[^;]{0,50}e", "u");
    const subject = stretch.repeat(Math.ceil(length / stretch.length)) + "e;qzx";
    for (let i = 0; i < 2; ++i) {
        const match = regExp.exec(subject);
        shouldBe(match && match.index + "+" + match[0].length, index + "+" + matched, regExp + " on " + length + " characters, search " + i);
    }
}
