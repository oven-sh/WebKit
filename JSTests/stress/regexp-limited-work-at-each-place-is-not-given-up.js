//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// The limit that these tell apart is a hundred million turns, so the two long searches cannot be shorter.
// A search that does a limited work at each place ends by itself, so it is not given up after a number of turns. Giving it up was the answer that there is no match.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

for (const [regExp, unit, length, found] of [
    [/(?:ab?){0,1000}e/, "a", 102000, 1001],
    [/(?:ab?){0,1000}e/y, "a", 900, 901],
    // It has too many states for a table of failed searches.
    [/(?:ab?){0,3000}e/, "a", 40000, 3001],
]) {
    const subject = unit.repeat(length) + "e";
    const match = regExp.exec(subject);
    shouldBe(match?.index, subject.length - found, `index of ${regExp}`);
    shouldBe(match[0].length, found, `length of ${regExp}`);
}

// In a regular expression that only the bytecode interpreter runs without the JIT.
{
    const length = 102000;
    shouldBe(/(?:(?<n>a)b?|(?<n>c)){0,1000}e/.exec("a".repeat(length) + "e")?.index, length - 1000, "two groups of one name");
}
