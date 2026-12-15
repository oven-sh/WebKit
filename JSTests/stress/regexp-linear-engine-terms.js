//@ runDefault
//@ run("forced", "--forceRegExpLinearEngine=1")
//@ run("table", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0")

// What the random patterns of regexp-linear-engine-matches-specification.js do not have, or too seldom.

const isForced = jscOptions().forceRegExpLinearEngine;

function check(regExp, subject, expected) {
    const before = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
    const actual = regExp.exec(subject);
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${regExp}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
    if (isForced && $vm.regExpLinearEngineCounts().answeredByLinearEngine === before)
        throw new Error(`${regExp} was declined`);
}

// A term has the flags of its modifiers.
check(/a(?i:b)/, "ABaB", ["aB"]);
check(/(a)(?i:\1)/, "aA", ["aA", "a"]);
check(/(?i:\b)./u, "-\u017f", ["\u017f"]);
check(/(?m:^)b./, "ab1\nb2", ["b2"]);

// A class tries its longest string first, in either direction, and the empty one last.
check(/([\q{abc|ab|}a])([\q{|c}])c/v, "abc", ["abc", "ab", ""]);
check(/(?<=([\q{ab|b}])+)c/v, "abbc", ["c", "ab"]);
check(/[\q{ks}]\p{Emoji_Keycap_Sequence}/iv, "\u212a\u017f1\ufe0f\u20e3", ["\u212a\u017f1\ufe0f\u20e3"]);
// The last code point, which is the only one of its kind in its page of the alphabet.
check(/[^\0-\u{10fffe}]/u, "\u{10fffe}\u{10ffff}", ["\u{10ffff}"]);

// An optional lookahead never captures, and a number beyond the last group is a character.
check(/(?=(a))*a(?=(b))+\142/, "ab", ["ab", undefined, "b"]);

// The parser makes two groups of one that is repeated in a lookbehind.
check(/(?<=(?:(a)|b){1,2})c/, "bac", ["c", undefined]);
check(/(?<=(?:(?=.(.)).)+)c/, "abc", ["c", "b"]);

// A number refers to its own group, not to the others of that name.
check(/(?:(?<n>a)|(?<n>b))\1c/, "bbc", ["bc", undefined, "b"]);
// Inside a group of its name a reference is empty, also when backtracking has been through that group before.
check(/(?<n>x)|(?<n>.+?\k<n>)$/, "ab", ["ab", undefined, "ab"]);
check(/(?<n>x)|(?<n>a|\k<n>)a/, "ab", ["a", undefined, ""]);
check(/(?:(?<n>a)|(?<n>b\k<n>))+$/, "ab", ["ab", undefined, "b"]);
check(/(?<=(?<n>x)|^(?<n>\k<n>.+?))!/, "ab!", ["!", undefined, "ab"]);
// The lookarounds in one that has a reference still capture.
check(/(a)(?=\1(?=(b))(?=(.c)))/, "aabc", ["a", "a", "b", "bc"]);
// Any group of a lookaround can be the one that is referenced.
check(/(?=(a)(b))a\2/, "ab", ["ab", "a", "b"]);
// A lookaround that begins with a reference can begin with any character.
check(/(a)(?=\1b|b)./, "aab", ["aa", "a"]);
// What has failed with one text can match with another, also where only a lookaround reads it.
check(/(a|b).*?(?=\1!)/, "abxb!", ["bx", "b"]);

// Each copy of a counted repetition leads into a loop. With another loop around both, the table has to come back to all of them.
check(/^\d{1,20}(?:ab|c)*$/, "12abcab", ["12abcab"]);
check(/^(?:\d{1,20}(?:ab|c)*-)*$/, "12abc-3cab-456ab-", ["12abc-3cab-456ab-"]);

// One alternative that can be empty is enough to match inside a surrogate pair.
check(/^.*(?:x|\B).*$/u, "a\u{1f600}b", null);

// Counts that a subject cannot reach are not unrolled, until one comes that can.
for (let length = 28; length < 72; ++length) {
    const subject = "a".repeat(length);
    check(/a{0,33}/, subject, [subject.slice(0, 33)]);
    check(/(?:a|^){2,67}/, subject, [subject.slice(0, 67)]);
    check(/^(?:^|a){2,35}?$/, subject, length <= 35 ? [subject] : null);
    check(/^(?:|a){2,35}/, subject, [subject.slice(0, 33)]);
    check(/(a){65}|a/, subject, length >= 65 ? [subject.slice(0, 65), "a"] : ["a", undefined]);
    check(/^(?:a?){65}$/, subject, length <= 65 ? [subject] : null);
    check(/a(?<!a{33})$/, subject, length < 33 ? ["a"] : null);
}

// The table captures where too many groups can take the same character, but not in the next match.
{
    const groups = "(a)?".repeat(200);
    const none = Array(198).fill(undefined);
    for (const regExp of [new RegExp(`-${groups}(?=!+$)`), new RegExp(`-(?=${groups}!)a*`)]) {
        check(regExp, "-aa!", ["-aa", "a", "a", ...none]);
        check(regExp, "-!", ["-", undefined, undefined, ...none]);
        check(regExp, "--a!!", ["-a", "a", undefined, ...none]);
    }
}

// These counts make no instructions, and would never be unrolled to their end.
if (!/a|b(?:(?:\1{99999}){99999}){99999}(c)/.test("a"))
    throw new Error("did not match");
