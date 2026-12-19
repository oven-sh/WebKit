//@ runDefault("--useDollarVM=1", "--useRegExpJIT=0")

// A search that does a limited work at each place may still do the same work again and again from place to place. Where it takes many steps, a table of failed searches finishes it.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const letters = "a".repeat(8000);

for (const [regExp, subject, index, length] of [
    [/a(?:\w{1,3} ?){2,5}$/gm, letters + "!", undefined],
    [/a(?:\w{1,3} ?){2,5}$/gm, letters + "!\n" + "a".repeat(20), 8006, 16],
    [/a(?:\w{1,3} ?){2,5}$/m, letters + "!\nabc ab", 8002, 6],
]) {
    const match = regExp.exec(subject);
    shouldBe(match?.index, index, `index of ${regExp}`);
    shouldBe(match?.[0].length, length, `length of ${regExp}`);
    shouldBe($vm.regExpSearchesLeftToTable(regExp) > 0, true, `${regExp} is left to the table`);
}

// A search that ends soon needs none.
for (const subject of ["abc ab", "ab cd ef!", "a".repeat(40) + "!"]) {
    const regExp = /a(?:\w{1,3} ?){2,4}$/g;
    regExp.exec(subject);
    shouldBe($vm.regExpSearchesLeftToTable(regExp), 0, `searches of a short text with ${regExp}`);
}
