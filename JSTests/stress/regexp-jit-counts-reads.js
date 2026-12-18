// A search that reads the same characters again and again is left to the interpreter.
function shouldBe(actual, expected, what)
{
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(what + ": " + JSON.stringify(actual)?.slice(0, 200) + " instead of " + JSON.stringify(expected)?.slice(0, 200));
}

const length = 5000;
const letters = "a".repeat(length);
const wide = "あ".repeat(length);

const searches = [
    [/a*b/, letters + "c" + "ab", [length + 1, "ab"]],
    [/a*?b/, letters + "c" + "ab", [length + 1, "ab"]],
    [/(a*)(b)/, letters + "c" + "ab", [length + 1, "ab", "a", "b"]],
    [/[^x]*z/, letters, null],
    [/(?=a*b)a/, letters + "cab", [length + 1, "a"]],
    [/(?=a*?b)a/, letters + "cab", [length + 1, "a"]],
    [/(?!a*[^b])x|y/, letters + "y", [length, "y"]],
    [/(?:a+)+b/, letters + "cab", [length + 1, "ab"]],
    [/(?:a|b|ab)*c/, "ab".repeat(length) + "dabc", [2 * length + 1, "abc"]],
    [/(?:a*){1}b/, letters + "cab", [length + 1, "ab"]],
    [/あ*b/, wide + "cあb", [length + 1, "あb"]],
    [/[぀-ゟ]*b/u, wide + "cあb", [length + 1, "あb"]],
    [/\u{1f600}*b/u, "\u{1f600}".repeat(length) + "\nb", [2 * length + 1, "b"]],
];

function exec(regExp, subject)
{
    const match = regExp.exec(subject);
    return match && [match.index, ...match];
}
noInline(exec);

for (const [regExp, subject, expected] of searches) {
    shouldBe(exec(regExp, subject), expected, regExp + " first");
    shouldBe(exec(regExp, subject), expected, regExp + " again");
    shouldBe(regExp.test(subject), expected !== null, regExp + " test()");
    shouldBe(subject.search(regExp), expected ? expected[0] : -1, regExp + " search()");
    const global = new RegExp(regExp.source, regExp.flags + "g");
    shouldBe(subject.replace(global, "") === subject, expected === null, regExp + " replace()");
}

// A long run that is no match.
const run = 300000;
for (const [regExp, unit, rest, index] of [
    [/\s+$/, " ", "1 b", null],
    [/\s+$/, " ", "1 ", run + 1],
    [/ +$/, " ", "1 ", run + 1],
    [/[a-z]+$/, "a", "1ab", run + 1],
    [/(a+)$/, "a", "1a", run + 1],
    [/\s*,$/, " ", "1,", run + 1],
    [/[ \t]+\n/, "\t", "1\n", null],
    [/\w+@/, "a", " @", null],
    [/(\w+)\s*=/, "a", "- =", null],
]) {
    const subject = unit.repeat(run) + rest;
    shouldBe(exec(regExp, subject)?.[0] ?? null, index, regExp + " on one run");
    shouldBe(regExp.test(subject), index !== null, regExp + " test() on one run");
}

// Two groups of one name.
{
    const regExp = /(?:(?!(?:a|b)*d)a)*c(?:(?<n>y)|(?<n>z))?/;
    shouldBe(regExp.test(letters + "cz"), true, regExp + " test()");
    shouldBe(exec(regExp, letters + "cz"), [0, letters + "cz", undefined, "z"], regExp + " exec()");
    shouldBe(regExp.test(letters), false, regExp + " test() without a match");
}

// In optimized code.
function count(subject)
{
    let found = 0;
    for (let i = 0; i < 20; ++i)
        found += /[a-c]*f/.test(subject);
    return found;
}
noInline(count);
for (let i = 0; i < testLoopCount / 10; ++i)
    shouldBe(count(i & 1 ? "aaf" : "aa"), i & 1 ? 20 : 0, "short subject");
shouldBe(count(letters), 0, "long subject");
shouldBe(count(letters + "f"), 20, "long subject with a match");
shouldBe(count("aaf"), 20, "short subject behind a long one");

// Long searches that read each character a few times.
const words = "some words, and more of them; ".repeat(length);
shouldBe(words.match(/\w+/g).length, 6 * length, "words");
shouldBe(words.match(/\w+(?=;)/g).length, length, "words in front of a semicolon");
shouldBe(words.match(/.*?;/g).length, length, "up to a semicolon");
shouldBe(/\w+\d/.test(words), false, "no word ends with a digit");
shouldBe(/^.*x$/.test(letters.repeat(200)), false, "one run");
shouldBe(/^(?:\w+, )+x/.test("word, ".repeat(length)), false, "repeated group");
