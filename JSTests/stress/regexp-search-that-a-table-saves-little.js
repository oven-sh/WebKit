//@ runDefault("--useDollarVM=1", "--useRegExpJIT=0")
//@ runDefault
//@ runDefault("--useRegExpImageMode=1")

// With these patterns a search does only a limited work at each place. In a subject that is too long for a whole table of failed searches it goes on without one.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const letters = 150000;
// Each alternative is tried at each place, and each has a last letter of its own. In the subject those stand behind a wrong one.
const lastLetters = Array.from({ length: 80 }, (_, i) => String.fromCharCode(0x4e00 + i));
const line = lastLetters.map(letter => "abcx".repeat(5) + "z" + letter).join("");
const lines = line.repeat(Math.ceil(letters / line.length));
const pairs = "ab".repeat(letters / 2);

for (const [source, flags, run, inTheMiddle, index, length] of [
    [lastLetters.map(letter => "[a-m]?[b-n]?[c-o]?x" + letter).join("|"), "g", lines, "abx" + lastLetters[7], lines.length, 4],
    [lastLetters.map(letter => "(?:a|bc?)(?:c|ab?)?(?:a|b)?x" + letter).join("|"), "gu", lines, "abx" + lastLetters[7], lines.length, 4],
    ["(?:ab?){0,64}e", "g", pairs, "ababe", letters - 124, 129],
    ["((?:ab){0,64})(a?)e", "g", pairs, "ababe", letters - 124, 129],
]) {
    const subject = run + inTheMiddle + run;
    const regExp = new RegExp(source, flags), name = `/${source.slice(0, 40)}/${flags}`;
    // Again and again with one object, and from its start each time.
    for (let i = 0; i < 2; ++i) {
        regExp.lastIndex = 0;
        const match = regExp.exec(subject);
        shouldBe(match?.index, index, `search ${i} with ${name}`);
        shouldBe(match[0].length, length, `length of match ${i} of ${name}`);
        shouldBe(regExp.exec(subject), null, `a second match of ${name}`);
    }
    if (globalThis.$vm)
        shouldBe($vm.regExpSearchesLeftToTable(regExp), 0, `searches with ${name} that are left to the table`);
}
