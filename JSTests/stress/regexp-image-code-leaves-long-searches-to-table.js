//@ runDefault("--useDollarVM=1", "--useRegExpImageMode=1")

// The counts belong to a pattern and its flags, so no pattern stands in two of these lists.
// Code in an image leaves a long search to the table of failed searches, whether or not the limits of the pattern keep the work at each place small.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const letters = "a".repeat(8000);

for (const [regExp, subject, index, length] of [
    [/a(?:\w{1,3} ?){2,5}$/gm, letters + "!", undefined],
    [/a(?:\w{1,3} ?){2,5}$/gm, letters + "!\n" + "a".repeat(20), 8006, 16],
    [/b?(?:x?a){1,500}?$/g, "xa".repeat(8000) + "!", undefined],
    [/(?:\w|[ ,]){1,300}zebra/, "a cat, ".repeat(2000) + "#zebra", undefined],
    [/(?:a|b|ab){1,200}(?:a|aa){1,200}!/, "ab".repeat(2000) + "#" + "a".repeat(120) + "!", 4001, 121],
]) {
    const match = regExp.exec(subject);
    shouldBe(match?.index, index, `index of ${regExp}`);
    shouldBe(match?.[0].length, length, `length of ${regExp}`);
    shouldBe($vm.regExpSearchesLeftToTable(regExp) > 0, true, `${regExp} is left to the table`);
}

// It finishes short searches itself, and long ones in which the table would get on more slowly or that hold no text that every match holds.
for (const [regExp, subject, index] of [
    [/a(?:\w{1,3} ?){2,4}$/g, "a".repeat(40) + "!", undefined],
    [/((?:\\{2}){0,64})(\\?)\|/g, "\\".repeat(20000) + "|", 19871],
    [/(?:a|ab){1,500}$/, letters, 7500],
    [/(?:\w|[ ,]){1,200}zebra/, "a cat, ".repeat(2000) + "!", undefined],
]) {
    shouldBe(regExp.exec(subject)?.index, index, `index of ${regExp}`);
    shouldBe($vm.regExpSearchesLeftToTable(regExp), 0, `searches with ${regExp} that are left to the table`);
}

// This has too many states for a table. The code looks for the end that every match has after some turns, and goes on if that can still come.
for (const [subject, index] of [["xa".repeat(4000) + "!", undefined], ["xa".repeat(4000) + "!\n" + "xa".repeat(50), 8002], ["xa".repeat(3000), 0]]) {
    const regExp = /b?(?:x?a){1,5000}?$/g;
    shouldBe(regExp.exec(subject)?.index, index, `index of ${regExp} in ${subject.length} characters`);
    shouldBe($vm.regExpSearchesLeftToTable(regExp), 0, `searches with ${regExp} that are left to the table`);
}
{
    const regExp = /(?:ab?){0,3000}e/;
    shouldBe(regExp.exec(letters + "!" + letters + "e")?.index, 13001, `index of ${regExp}`);
}
