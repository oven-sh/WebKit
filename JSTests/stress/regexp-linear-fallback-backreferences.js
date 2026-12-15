//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("forced", "--forceRegExpLinearEngine=1")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Backtracking alone either reaches Yarr::matchLimit on these and reports no match, or does not finish.

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

function check(regExp, subject, expected) {
    shouldBe(regExp.exec(subject), expected, regExp);
    shouldBe(regExp.test(subject), !!expected, regExp);
}

const a = "a".repeat(60);
check(/(a+)+b|(!)\2/, a + "!!", ["!!", undefined, "!"]);
// Only the reference fails, so no branch can be ruled out beforehand.
check(/(["'])(?:a+)+\1|!/, `"${a}'!`, ["!", undefined]);
check(/(["'])(?:(?!\1)a+)+\1|!/, `"${a}'!`, ["!", undefined]);
check(new RegExp(`^(a)${"\\1*".repeat(30)}\\d|!`), a + "!", ["!", undefined]);
check(new RegExp(`^(a)${"\\1*?".repeat(30)}\\d|!`), a + "!", ["!", undefined]);

check(/(?:a+)+b|(k)\1/iu, a + "k\u{212a}", ["k\u{212a}", "k"]);
check(/(?:a+)+b|(k)\1|!/i, a + "k\u{212a}!", ["!", undefined]);
check(/(?:a+)+b|(?<=\1(x+))!/, a + "xxxxx!", ["!", "xx"]);
check(/(?:a+)+b|(?=(x+))\1x|!/, a + "xxx!", ["!", undefined]);
check(/(?:a+)+b|(\ud83d)\1|!/u, a + "\ud83d\u{1f600}!", ["!", undefined]);
check(/(?:a+)+b|(?:(?<n>x)|(?<n>y))+\k<n>/, a + "xyyx", ["xyy", undefined, "y"]);
check(/(?:a+)+b|(?:(?<n>x)|(?<n>y))z\k<n>$/, a + "yzy", ["yzy", undefined, "y"]);
shouldBe(/(?:a+)+b|(?:(?<n>x)|(?<n>y))\k<n>/.exec(a + "xyy").groups.n, "y", "duplicate names");

// Each text takes a pass over the subject before anything that is remembered is of use. That is no reason to give up if they are few.
function shouldNotBeLeftToBacktracking(regExp, tags) {
    const before = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
    shouldBe(regExp.test(tags.repeat(10000 / tags.length) + "</x>"), false, regExp);
    shouldBe($vm.regExpLinearEngineCounts().answeredByLinearEngine - before, 1, `${regExp}: answers of the linear engine`);
}
shouldNotBeLeftToBacktracking(/<(t[dh])>.*?<\/\1>/i, "<td><th>");
shouldNotBeLeftToBacktracking(/<(?=(h[1-6])>)(.*?)<\/\1>/i, "<h1><h2><h3><h4>");
shouldNotBeLeftToBacktracking(/<([1-4]{2}|hr)>.*?<\/\1>/i, "<11><12><13><14><21><22><23><24><31><32><hr>");
// The ways to spell a word are one text, unless some reference can tell them apart.
const spellings = Array.from({ length: 128 }, (_, bits) => "heading".replace(/./g, (letter, i) => bits >> i & 1 ? letter.toUpperCase() : letter));
shouldNotBeLeftToBacktracking(/<(heading\d)>.*?<\/\1>/i, spellings.map((word, i) => `<${word}${i % 3}>`).join(""));
check(/(?:a+)+b|(x).*\1(?-i:\1)\1/i, a + "xX-XXX", ["X-XXX", "X"]);

// Only the forced engine gets these. The table has 64 positions to a word, and a reference can end in another one.
for (let length = 0; length < 130; ++length)
    check(/(ab)\1c+$/, "-".repeat(length) + "abab" + "c".repeat(70), ["abab" + "c".repeat(70), "ab"]);
check(/(a)(?!b\1)b./, "abac abx", ["abx", "a"]);
// The second way to the same place has the same characters in other groups.
check(/^(?:(a)(bc)|(ab)(c))d*(?:\1\2x|\3\4!)/, "abcddabc!", ["abcddabc!", undefined, undefined, "ab", "c"]);
// It has another text of the same length, also for a lookahead and for the 33rd group that is referenced, or a long one with another bound.
check(/(.).*\1/, "abb", ["bb", "b"]);
check(/(.).*(?=\1)/, "abb", ["b", "b"]);
check(new RegExp(`${"()".repeat(32)}(.).*${Array.from({ length: 33 }, (_, i) => `\\${i + 1}`).join("")}`), "abb", ["bb", ...Array(32).fill(""), "b"]);
check(/(a+)b.*-\1$/, `a${a + a}b-${a + a}`, [`${a + a}b-${a + a}`, a + a]);
check(/(a+)a*b.*-\1$/, `a${a + a}b-${a + a}`, [`a${a + a}b-${a + a}`, a + a]);
shouldBe("baa-aa-".replace(/(a??)*\1+/g, "[$1]"), "[]b[a][]-[a][]-[]", "texts of the match before");
// A lookaround can begin with a reference, capture behind one, and come to the middle of a surrogate pair by one.
check(/^(b)(?=\1*a)/, "bba", ["b", "b"]);
check(/(a)(?:(?=\1(?=.(.))).){2}/, "aaabc", ["aaa", "a", "c"]);
check(/(?<=.\1-(\ude00))!/u, "\u{1f600}-\ude00!", null);
// A lookbehind and what is behind it come to the same place.
check(/()(?<=^a*\1)b*/, "", ["", ""]);
// A group that is open in a lookbehind is told by its end.
check(/(?<=^\1-(a*)a*)$/, "a-aa", ["", "a"]);
// What is behind a lookahead depends on a text that the lookahead does not.
check(/()(.)(?=a*\1).*\2/, "xbb", ["bb", "", "b"]);
// A reference sees what a lookahead in a lookahead has captured.
check(/(?=(?=(a+)))\1b/, "aab", ["aab", "aa"]);
// The only reference is in a lookahead that fails wherever it is, but what the lookbehind captures still cannot wait for the end of the match.
check(/(?<=(x)a*)!(?:(?!\w*|\1)b)?/, "xaa!", ["!", "x"]);
// What the first search has learned of empty iterations holds for the second.
const repeated = /((a?\1?)*){2,}\1/g;
for (let i = 0; i < 2; ++i) {
    repeated.lastIndex = 1;
    shouldBe(repeated.exec("cac"), ["a", "", undefined], "repeated search");
}
