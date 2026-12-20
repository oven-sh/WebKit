//@ runDefault("--useConcurrentJIT=0")
//@ runDefault("--useConcurrentJIT=0", "--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// The table of failed searches finishes the search of the first subject, and the next search of a subject of the same length begins with it. There it is given up. The search then goes on as on
// an object that has made none.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const length = 120000;
const finishedWithTable = "ab".repeat(length / 2 - 1) + "#!";
const tooLongForTable = "a".repeat(length - 1) + "!";

const regExp = /(?:a|b|ab){0,5000}!/;
regExp.exec(finishedWithTable);

// Objects with the same pattern and flags share what earlier searches have shown. The flag makes this one new, and changes nothing else.
const index = /(?:a|b|ab){0,5000}!/s.exec(tooLongForTable)?.index;
for (let i = 0; i < 3; ++i)
    shouldBe(regExp.exec(tooLongForTable)?.index, index, `search ${i}`);
