//@ runDefault
//@ runDefault("--useRegExpJIT=0")
// Behind Yarr::matchLimit a match goes on with a table of the searches that have failed. Each of them may read a run up to the end of the subject, so without knowing where the runs end
// the time grows with the square of the length: ten minutes at a million characters.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const length = 1000000;
const run = "a".repeat(length);
for (const pattern of [
    /^([a-z]+[a-z0-9]*)+$/,
    /^(?:[a-z]+[a-z0-9]*[a-z_]*)+$/,
    /^(?:(?=[a-z]+)[a-z]+[a-z0-9]*)+$/,
    /^([\p{L}--[0-9]]+[\p{L}\d]*)+$/v,
]) {
    shouldBe(pattern.test(run + "!"), false, `${pattern}, no match`);
    shouldBe(pattern.test(run), true, `${pattern}, a match`);
}
shouldBe("aあ".repeat(length / 2).concat("!").search(/^([a-zあ]+[a-z0-9あ]*)+$/), -1, "16-bit");

// The match is found, however long the subject is.
const pattern = /^(?:[a-z]+[a-z0-9]*)+!|(?<end>[#?])$/;
for (const [subject, index, end] of [[run + "#", length, "#"], [run + "!", 0, undefined], ["a1".repeat(length / 2) + "?", length, "?"]]) {
    const match = pattern.exec(subject);
    shouldBe(match?.index, index, `${subject.slice(-1)}, the index`);
    shouldBe(match.groups.end, end, `${subject.slice(-1)}, the group`);
}

// Runs that the same set reads on both sides of another character.
shouldBe(/^(?:[a-z]+;?[a-z0-9]*)+$/.test((run.slice(length / 2) + ";").repeat(2) + "!"), false, "two runs");
