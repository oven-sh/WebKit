// A regular expression that has reached the match limit once does not spend its turns again on every later match.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

shouldBe(("a".repeat(1000) + "\u00e9").split(/(?<n>(?:(?!x$)(?:a|b|.))*)\d/y).length, 1, "split at every position");
shouldBe(("ba".repeat(300) + "\u00e9").split(/((?!'')(?:a|b|.))+?((?:(?!-->)[a-z])*?)((?:(?<!\n).)*)\s*-->/gvy).length, 1, "split with lookbehinds");

const digits = /(?<n>(?:(?!x$)(?:a|b|.))*)\d/;
shouldBe(digits.test("a".repeat(100)), false, "no digit");
for (let i = 0; i < 100; ++i) {
    shouldBe(digits.exec("ab" + i)[0], "ab" + i, "a digit");
    shouldBe(digits.test("a".repeat(100) + "\u3042"), false, "no digit, 16-bit");
}
