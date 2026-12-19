//@ runDefault("--useConcurrentJIT=0")
//@ runDefault("--useConcurrentJIT=0", "--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// This search has the same answer each time on the same object, whichever way the search before it was finished. The attempt at the first place has too many ways to fail for any limit, but
// the end that every match has rules it out. Code from an image may end this search at its own limit, and then it does so each time.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const part = "ab".repeat(350) + "#" + "a".repeat(120) + "#";
const narrow = part.repeat(9).slice(0, 3999) + "!";
const wide = String.fromCharCode(0x436) + narrow.slice(1);

function testEqualAnswers() {
    const regExp = /(?:a|b|ab){0,5000}!/;
    const index = regExp.exec(narrow)?.index;
    shouldBe(regExp.exec(narrow)?.index, index, "second search");
    shouldBe(regExp.exec(narrow)?.index, index, "third search");
}

function testMatch(subjects) {
    const regExp = /(?:a|b|ab){0,5000}!/;
    const global = /(?:a|b|ab){0,5000}!/g;
    for (const subject of subjects) {
        const match = regExp.exec(subject);
        shouldBe(match?.index, 3989, "index");
        shouldBe(match?.[0], "aaaaaaaaaa!", "match");
        shouldBe(regExp.test(subject), true, "test");
        shouldBe(subject.match(global)?.join(), "aaaaaaaaaa!", "match()");
        shouldBe(subject.replace(global, ""), subject.slice(0, 3989), "replace");
    }
}

testEqualAnswers();
if (!jscOptions().useRegExpImageMode) {
    testMatch([narrow, narrow, wide, wide]);
    testMatch([wide, wide, narrow, narrow]);
}
