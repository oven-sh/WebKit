//@ skip if $memoryLimited
//@ runDefault
//@ runDefault("--useRegExpImageMode=1")

// At every match an attempt first fails after trying many ways to split the letters. The interpreter then finishes the search and remembers the failed attempts.
// The loop must not run the compiled code up to its limit at each match again: the limit grows with the length of the subject.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const pieces = 4000;
const subject = ("a".repeat(40) + "c").repeat(pieces);
const pattern = () => /(a+)+b|c/g;

shouldBe(subject.match(pattern()).length, pieces, "match()");
shouldBe(subject.replace(pattern(), "").length, pieces * 40, "replace()");
shouldBe(subject.replace(pattern(), match => match + match).length, pieces * 42, "replace() with a function");
{
    const regExp = pattern();
    let count = 0;
    while (regExp.exec(subject))
        ++count;
    shouldBe(count, pieces, "exec()");
}

// One long search, and then many short ones. These must not pay for the length of the subject either.
{
    const letters = 20000;
    const matches = 100000;
    const subject = "a".repeat(letters) + "c".repeat(matches);
    for (const regExp of [pattern(), /(?:a|aa)*b|c/g]) {
        shouldBe(subject.replace(regExp, "").length, letters, `replace() of ${regExp} behind a long search`);
        let count = 0;
        while (regExp.exec(subject))
            ++count;
        shouldBe(count, matches, `exec() of ${regExp} behind a long search`);
    }
}

// An attempt that fails in front of its first choice must not read the rest of the run again at each place.
for (const regExp of [/[a-z]+[0-9]+(?:=|==)*;|[A-Z]/, /[a-z]+[0-9]+(?:=|==)+;|,/])
    shouldBe(regExp.exec("a".repeat(400000) + "1 "), null, `exec() of ${regExp}`);

// Each of these attempts reads to the end of the subject, and goes back through all of it or looks ahead in it.
{
    const subject = ("a".repeat(4000) + "c").repeat(25);
    for (const [regExp, matches] of [[/[a-z]*b|c/g, 25], [/a(?=.*z)|c/g, 25], [/[a-z]*?[0-9]|c/g, 25]]) {
        shouldBe(subject.match(regExp).length, matches, `match() of ${regExp}`);
        shouldBe(subject.replace(regExp, "").length, 4000 * matches, `replace() of ${regExp}`);
    }
}

// What .* takes around a match is a line, and a match must not pay for the whole rest of the subject.
{
    const lines = 12000;
    const line = "a".repeat(40) + "cb";
    const subject = (line + "\n").repeat(lines);
    for (const regExp of [/.*(?:a|aa)*b.*/g, /.*(?:a|aa)*b.*$/gm]) {
        const found = subject.match(regExp);
        shouldBe(found.length, lines, `match() of ${regExp}`);
        shouldBe(found.every(match => match === line), true, `the matches of ${regExp}`);
    }
}

// Each of many alternatives has rows of its own in the table of failed searches.
{
    const alternatives = Array.from("bdefghijklmn", letter => `(?:a|aa)*${letter}`).join("|");
    shouldBe(subject.match(new RegExp(alternatives + "|c", "g")).length, pieces, "match() with many alternatives");
}

// Other subjects of the same length, and shorter ones, get the right answers afterwards.
{
    const regExp = pattern();
    const search = text => {
        regExp.lastIndex = 0;
        return regExp.exec(text);
    };
    shouldBe(search(subject).index, 40, "the first match");
    const last = subject.length - 1;
    shouldBe(search("b".repeat(last - 1) + "ab").index, last - 1, "another subject of the same length");
    shouldBe(search("xaab")[1], "aa", "a short subject");
    shouldBe(search(subject).index, 40, "the first subject again");
    shouldBe(search("あ".repeat(last) + "c").index, last, "a subject of 16-bit characters");
}
