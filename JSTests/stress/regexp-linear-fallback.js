//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("forced", "--forceRegExpLinearEngine=1")
//@ run("table", "--useRegExpLinearAutomata=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("image-before-handing-over", "--useRegExpImageMode=1", "--regExpLinearEngineTimeShare=100")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Backtracking alone either reaches Yarr::matchLimit on these and reports no match, or does not finish.

load("./resources/regexp-time-limit.js", "caller relative");

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

function check(regExp, subject, expected) {
    shouldBe(regExp.exec(subject), expected, regExp);
    shouldBe(regExp.test(subject), !!expected, regExp);
}

const a = "a".repeat(60);

// One for each place where the backtracking engines count steps.
check(/^(?:(a+)+b|(a*)!)/, a + "!", [a + "!", undefined, a]);
check(/(?:a|aa)+b|!/, a + "!", ["!"]);
check(/(a*)*b|!/, a + "!", ["!", undefined]);
for (const piece of ["a?", "\\w?", "a??", "\\w??", "a*", "\\w*", "a*?", "\\w*?", "(?:aa)?", "(?:aa)??", "(?:\\wa|a\\w|a)"])
    check(new RegExp("^" + piece.repeat(40) + "\\d|!"), a + "!", ["!"]);
check(new RegExp("[\u{1f600}\u{1f601}]*".repeat(20) + "\\d|!", "u"), "\u{1f600}".repeat(60) + "!", ["!"]);
check(/(.*){1,3000}[bc]/, "b" + a, ["b", ""]);
check(/(?:[^(?!)]||){23}z/, "/(?:[^(?!)]||){23}z/", ["{23}z"]);

// What the other engine has to get right.
check(/(?:a+)+b|(?:(x)|(y))+/, a + "xy", ["xy", undefined, "y"]);
check(/(?:a+)+b|x(y*?)+/, a + "xyy", ["xyy", "y"]);
check(/(?=(a+)+b|(a+)(?=(!)))/, a + "!", ["", undefined, a, "!"]);
check(/(?<=x(?:a+)+|(a)(a+))!/, a + "!", ["!", "a", a.slice(1)]);
check(/(?:a+)+b|[\q{xy|x}\p{RGI_Emoji_Flag_Sequence}]+/v, a + "xyx\u{1f1ef}\u{1f1f5}", ["xyx\u{1f1ef}\u{1f1f5}"]);
check(/(?<=\u{1f600})a$/u, "b\u{1f600}a", ["a"]);
check(/(?<=^(..))!/u, "\ud83d\ud83d!", ["!", "\ud83d\ud83d"]);
check(/(?<=(?:(a)|b){1,2})!/, "ba!", ["!", undefined]);
shouldBe(/(?<n>a+)+b|(?<n>!)|(?<n>x)/.exec(a + "!").groups.n, "!", "duplicate names");
shouldBe(`${a}!${a}!`.replace(/(?:a+)+b|(!)/g, "[$1]"), `${a}[!]${a}[!]`, "replace");
shouldBe(`${a}!${a}`.split(/(?:a+)+b|!/), [a, a], "split");
shouldBe([/(?:a+)+b|(!)/.test(a + "!"), RegExp.$1], [true, "!"], "RegExp.$1");
for (const regExp of [/(?:a+)+b|a*!/g, /(?:a+)+b|a*!/y]) {
    shouldBe([regExp.test(a + "!" + a), regExp.lastIndex], [true, 61], regExp);
    shouldBe([regExp.test(a + "!" + a), regExp.lastIndex], [false, 0], regExp);
}

// How far from the end a match can begin, and what can be before one.
check(/[^]{2}$/u, "a\u{1f600}\u{1f600}", ["\u{1f600}\u{1f600}"]);
check(/(?<=a|cd)x/, "bdx", null);

// The engines have to agree that nothing matches inside a surrogate pair.
for (const regExp of [/^.*\B.*$/u, /^.*\B(?=.).*$/u, /^.*\B(?=.?).*$/u, /^.*\B(?!a).*$/u, /^.*\B(?<=.).*$/u])
    check(regExp, "a\u{1f600}b", null);
check(/.*\B.*/su, "a\u{1f600}b", null);
check(/.*\B.*/u, "a\u{1f600}b\ncd", ["cd"]);
check(new RegExp(".*\\B" + "(?:x*|y*)".repeat(40) + ".*", "u"), "a\u{1f600}b\ncd", ["cd"]);
// There is no pair without /u, next to a lone surrogate, or at the ends of a substring that cuts one.
check(/.*\B.*/, "a\u{1f600}b", ["a\u{1f600}b"]);
for (const subject of ["a-\ude00b", "a\ud83d-b", "\u{1f600}a-b-c-d-e-f-g-h".slice(1), "a-b-c-d-e-f-g-h\u{1f600}".slice(0, -1)])
    check(/.*\B.*/u, subject, [subject]);

// Patterns that it declines are still matched to the end.
check(new RegExp(`(a+)+b|!${"(?=".repeat(9)}!${")".repeat(9)}`), a.slice(0, 14) + "!!", ["!", undefined]);
check(/(a+)+b|(?:!{1,1000}){1,1000}/, a.slice(0, 16) + "!!".padEnd(1000), ["!!", undefined]);

// It declines that one only for a subject that could reach the counts.
check(/(a+)+b|(?:!{1,1000}){1,1000}/, a + "!!", ["!!", undefined]);
check(/(a+)+b|(?:-{1000}){1000}|!/, a + "-!", ["!", undefined]);

// A loop that ends the pattern never goes back, so only its lookahead can poll.
shouldBe(/(?:\w(?=.*$))+/.exec("a".repeat(400000))[0].length, 400000, "lookahead in the last loop");

// Each match reads the rest of the subject. Other tests of that have a larger share of the time, so that they finish sooner.
// The time before a match's first poll is an estimate, which is far too low for a flat program that is not optimized.
shouldBe("a".repeat($vm.assertEnabled() ? 100000 : 600000).replace(/a*b|a/g, ""), "", "global search");
shouldNotHaveTakenMinutes();
