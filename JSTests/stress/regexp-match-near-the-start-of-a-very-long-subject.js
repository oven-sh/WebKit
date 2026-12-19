//@ skip if $memoryLimited or $hostOS == "windows"
//@ runDefault
//@ runDefault("--useRegExpJIT=0")

// The table of failed searches for the whole subject would be larger than it may become. The match lies near the place where the search begins.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const word = "a".repeat(50);
const subject = `${word}! `.repeat(160000);

for (const text of [subject, subject.slice(0, subject.length / 2) + "\u{3b1}"]) {
    const everyWord = /\b(?:([a-z]+[a-z0-9]*)+#|[a-z]+)/g;
    for (let i = 0; i < 2; ++i) {
        const match = everyWord.exec(text);
        shouldBe(match?.[0], word, `text of match ${i}`);
        shouldBe(match.index, i * 52, `index of match ${i}`);
    }
}

// A search that begins near the end.
{
    const everyWord = /\b(?:([a-z]+[a-z0-9]*)+#|[a-z]+)/g;
    everyWord.lastIndex = subject.length - 53;
    shouldBe(everyWord.exec(subject)?.index, subject.length - 52, "a match near the end");
}

// Runs that end far behind the last position of a partial table. The match in front of them is found, and a search that comes to them gives up as before.
{
    const everyWord = /\b(?:(?:[a-z]+1[a-z]*|[a-z]+2[a-z]*|#)+!|[a-z]+;)/g;
    const text = "ab; " + "a".repeat(8000000) + " cd;";
    shouldBe(everyWord.exec(text)?.index, 0, "a match in front of a long run");
}
