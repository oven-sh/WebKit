//@ skip if $memoryLimited
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault

// Code that is compiled ahead of time also counts the characters that its loops read, and leaves a search that reads the same ones again and again to the interpreter.

function shouldBe(actual, expected, message) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${message}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

const length = 50000;
const a = "a".repeat(length);
for (const [regExp, subject, expected] of [
    // Each text holds what every match needs, so the search has to run.
    [/^[a-c]*[a-d]*f/, a + "\nf", null],
    [/^[a-c]*([a-d]*)f/, a + "f\nf", [0, a + "f", ""]],
    [/^(.*?)(.*?);/, a + "\n;", null],
    [/^[ab]*?[ac]+;[xy]|[ab][ad]*a,[xy]/, a + "\n;a,x", null],
    // A run in the middle of an attempt that never goes back.
    [/a+b[a-c]+;[ab]+x|[ab][a-c]*[a-d]f/, "ab".repeat(length / 2) + "\n;xf", null],
    [/[ab]x?[a-c]+d|[ab][a-c]*[a-d]f/, a + "\nd\nf", null],
    // What a lookahead has read is read again at the next place.
    [/(?![a-d]*d;)[a-c];/, a + "d\n;", null],
    [/(?![a-d]*?d;)[a-c];/, a + "d\n;", null],
    [/(?![a-d]*d;)[a-c];/, a + "d\na;", [length + 2, "a;"]],
    [/(?=[a-d]*d;)[a-c]+/, a + "d\nabd;", [length + 2, "ab"]],
    // Loops that skip the starts in a run that has failed.
    [/([a-c]*)f/, a + "\nabcf", [length + 1, "abcf", "abc"]],
    [/[ab][a-c]{0,30000}[a-d]f/, a + "\nabcf", [length + 1, "abcf"]],
]) {
    for (let i = 0; i < 3; ++i) {
        const match = regExp.exec(subject);
        shouldBe(match && [match.index, ...match], expected, `${regExp}, search ${i}`);
        shouldBe(regExp.test(subject), !!expected, `${regExp} test(), search ${i}`);
    }
}

// Searches that read each character only a few times.
const words = "some words, and more of them; ".repeat(20000);
shouldBe(words.match(/\w+/g).length, 120000, "words");
shouldBe(words.match(/\w+(?=;)/g).length, 20000, "words in front of a semicolon");
shouldBe(words.match(/.*?;/g).length, 20000, "up to a semicolon");
shouldBe(words.replace(/(\w+) (\w+)/g, "$2 $1").length, words.length, "pairs of words");
shouldBe(/\w+\d/.test(words), false, "no word ends with a digit");
