//@ skip if $memoryLimited
//@ runDefault
//@ runDefault("--useRegExpImageMode=1")

// These patterns make no choice, so there is no failed search to remember. But each attempt in a run of letters reads it to its end, and the interpreter must not do that for every place of the run.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const letters = 20000;
const pieces = 100;
const subject = ("a".repeat(letters) + ",").repeat(pieces);

for (const regExp of [/a*b|,/g, /(a*)b|,/g, /\w*;|,/g, /[a-z]+[0-9]+=|,/g]) {
    shouldBe(subject.match(regExp).length, pieces, `match() of ${regExp}`);
    shouldBe(subject.replace(regExp, "").length, letters * pieces, `replace() of ${regExp}`);
    let count = 0;
    for (let match; match = regExp.exec(subject); ++count)
        shouldBe(match.index, count * (letters + 1) + letters, `exec() of ${regExp}`);
    shouldBe(count, pieces, `matches of ${regExp}`);
}

// The second pattern does make a choice, but its attempts fail in front of it.
for (const regExp of [/\s+$|,/g, /[a-z]+[0-9]+(?:=|==)+;|,/g]) {
    const spaces = regExp.source.startsWith("\\s");
    const runs = ((spaces ? " " : "a").repeat(letters) + ",").repeat(pieces);
    shouldBe(runs.match(regExp).length, pieces, `match() of ${regExp}`);
    shouldBe(runs.replace(regExp, "").length, letters * pieces, `replace() of ${regExp}`);
}

// A match that ends in a run, behind attempts that have failed there.
{
    const mixed = ("a".repeat(letters) + ",").repeat(3) + "a".repeat(letters) + "b,aab";
    const found = [...mixed.matchAll(/(a*)b|,/g)];
    shouldBe(found.map(match => match.index).join(), [letters, 2 * letters + 1, 3 * letters + 2, 3 * letters + 3, 4 * letters + 4, 4 * letters + 5].join(), "places");
    shouldBe(found[3][1].length, letters, "the group of the long match");
    shouldBe(found[5][1], "aa", "the group of the last match");
}
