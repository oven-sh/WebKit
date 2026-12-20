//@ runDefault("--useConcurrentJIT=0")
//@ runDefault("--useConcurrentJIT=0", "--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A long search is handed from one machine to another, which goes on where the last attempt began. That place belongs to one search: the next one of another subject begins at its own.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const letters = "abc".repeat(1200);
const regExp = /(?:[ab]c?){3,5000}e/i;

for (let i = 0; i < 2; ++i) {
    shouldBe(regExp.exec(letters + "!"), null, "no match");
    shouldBe(regExp.exec("abe" + "!" + letters + "!")?.index, undefined, "too few turns");
    shouldBe(regExp.exec("abce!".repeat(3) + "ababe" + letters)?.index, 15, "match at the beginning");
    shouldBe(regExp.exec(letters + "!" + "abcabe")?.index, letters.length + 1, "match at the end");
    shouldBe(regExp.exec(letters + "e")?.index, 0, "match of everything");
    shouldBe(regExp.exec(letters + "ж" + "aaae")?.index, letters.length + 1, "match at the end of a 16-bit subject");
}

// A match that takes in its whole line begins where the line does, so this search is made from its own start.
const lines = "first\n" + letters + "e\nthird";
const wholeLine = /^.*(?:[ab]c?){3,5000}e.*$/im;
const restOfLine = /.*(?:[ab]c?){3,5000}e.*/i;
for (const search of [wholeLine, restOfLine]) {
    for (let i = 0; i < 2; ++i) {
        const match = search.exec(lines);
        shouldBe(match?.index, 6, `index of ${search}`);
        shouldBe(match?.[0].length, letters.length + 1, `length of ${search}`);
        shouldBe(search.exec("first\n" + letters + "!\nthird"), null, `no match of ${search}`);
    }
}
