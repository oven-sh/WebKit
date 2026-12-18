//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// The table of failed searches takes at most 32 MB. On a longer subject it moves along with the search, so that a match behind its first places is found.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const run = "a".repeat(600000);
const pair = "\u{1f600}";
for (const [regExp, subject, found] of [
    [/(a{0,2}){0,12}e/, run + "e", 25],
    [/\b(?:a|aa){0,11}e|(?:a|aa){0,11}f/, run + "f", 23],
    // Characters of two units in front of the place where the table begins anew, and behind it.
    [/(?:a|aa){1,11}e/, pair + run + "e", 23],
    [/(?:a|aa){1,11}e/u, run + pair + "e" + pair + run + "e", 23],
]) {
    const match = regExp.exec(subject);
    shouldBe(match?.index, subject.length - found, `index of ${regExp}`);
    shouldBe(match[0].length, found, `length of ${regExp}`);
}
shouldBe(/(?:a|aa){0,11}e/.test(run + "f"), false, "test() without a match");

// Several matches in one subject.
{
    const regExp = /(?:a|aa){0,11}b|(a+)+b|c/g;
    const part = "a".repeat(40) + "c" + "d".repeat(999959);
    shouldBe(part.repeat(4).match(regExp).length, 4, "number of matches");
}
