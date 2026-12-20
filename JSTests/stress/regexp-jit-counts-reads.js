// A search that reads the same characters again and again is left to the interpreter.
function shouldBe(actual, expected, what)
{
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(what + ": " + JSON.stringify(actual)?.slice(0, 200) + " instead of " + JSON.stringify(expected)?.slice(0, 200));
}

const length = 3000;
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

// How many matches of a regular expression its code has left because it had read too much. Undefined where the code never counts.
function matchesLeft(regExp)
{
    return $vm.regExpMatchesBehindReadLimit(regExp);
}
// Where requests for executable memory fail at random, a regular expression may have no code, and the interpreter makes the match from the start.
const countsReads = matchesLeft(/a/) !== undefined && !jscOptions().useExecutableAllocationFuzz;

// A long run that is no match.
for (const [regExp, unit, rest, index] of [
    [/\s+$/, " ", "1 b", null],
    [/\s+$/, " ", "1 ", length + 1],
    [/ +$/, " ", "1 ", length + 1],
    [/[a-z]+$/, "a", "1ab", length + 1],
    [/(a+)$/, "a", "1a", length + 1],
    [/\s*,$/, " ", "1,", length + 1],
    [/[ \t]+\n/, "\t", "1\n", null],
    [/\w+@/, "a", " @", null],
    [/(\w+)\s*=/, "a", "- =", null],
]) {
    const subject = unit.repeat(length) + rest;
    const before = matchesLeft(regExp);
    shouldBe(exec(regExp, subject)?.[0] ?? null, index, regExp + " on one run");
    if (countsReads)
        shouldBe(matchesLeft(regExp) > before, true, regExp + " is left by exec()");
    const between = matchesLeft(regExp);
    shouldBe(regExp.test(subject), index !== null, regExp + " test() on one run");
    if (countsReads)
        shouldBe(matchesLeft(regExp) > between, true, regExp + " is left by test()");
}

// The code also gives up where a group has matched nothing. It hasn't read much there, and the matches are many.
for (const regExp of [/(?:\s*){2}=/g, /(a*|b){2}=/g, /(|\s*)+=/g, /(?:[a-z]*|[0-9]+){1,3}=/g]) {
    const matches = 500;
    const subject = "key=value;".repeat(matches);
    shouldBe(subject.replace(regExp, "").includes("="), false, regExp + " replace()");
    let found = 0;
    while (regExp.exec(subject))
        ++found;
    shouldBe(found, matches, regExp + " exec()");
    while (regExp.test(subject))
        --found;
    shouldBe(found, 0, regExp + " test()");
    if (countsReads)
        shouldBe(matchesLeft(regExp), 0, regExp + " has not read too much");
}

// The interpreter has no table for these. Code without the count makes the search, for two groups of one name at once, and for a run in front of a fixed number of characters once the count has run out.
{
    const letters = "a".repeat(1000);
    const regExp = /(?:(?!(?:a|b)*d)a)*c(?:(?<n>y)|(?<n>z))?/;
    shouldBe(regExp.test(letters + "cz"), true, regExp + " test()");
    shouldBe(exec(regExp, letters + "cz"), [0, letters + "cz", undefined, "z"], regExp + " exec()");
    shouldBe(regExp.test("a".repeat(200)), false, regExp + " test() without a match");
    if (countsReads)
        shouldBe(matchesLeft(regExp), 0, regExp + " is not left");
}
{
    const letters = "a".repeat(1000);
    const end = "bc".repeat(8);
    const regExp = /(a*)[bc]{16}|[de]/;
    for (let i = 0; i < 3; ++i) {
        const before = matchesLeft(regExp);
        shouldBe(regExp.test(letters), false, regExp + " test() without a match");
        shouldBe(exec(regExp, letters), null, regExp + " exec() without a match");
        if (countsReads)
            shouldBe(matchesLeft(regExp) > before, true, regExp + " is left without a match");
        shouldBe(exec(regExp, letters + end), [0, letters + end, letters], regExp + " exec()");
        shouldBe(exec(regExp, letters + "e"), [1000, "e", undefined], regExp + " exec() of the second alternative");
        shouldBe(regExp.test("b"), false, regExp + " test() of a short subject");
        shouldBe(exec(regExp, "a" + end), [0, "a" + end, "a"], regExp + " exec() of a short subject");
    }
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
