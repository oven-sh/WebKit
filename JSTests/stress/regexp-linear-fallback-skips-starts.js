//@ skip if not $jitTests
//@ runDefault
//@ run("polls", "--regExpStepsPerSliceForTesting=1", "--regExpLinearEngineTimeShare=0")

// In the JIT, the first run of a search skips the starts that it has ruled out, instead of paying for what it gives back.

function shouldBe(actual, expected, regExp, subject) {
    if (actual !== expected)
        throw new Error(regExp + " on " + JSON.stringify(subject.slice(0, 20)) + ": expected " + expected + " but got " + actual);
}

// A sticky pattern skips nothing.
function tryEachStart(sticky, subject, start) {
    for (; start <= subject.length; ++start) {
        sticky.lastIndex = start;
        const match = sticky.exec(subject);
        if (match)
            return match;
    }
    return null;
}

const subjects = [""];
for (let i = 0; subjects[i].length < 4; ++i)
    subjects.push(...["a", "b", "\n"].map(character => subjects[i] + character));
subjects.push("aaabaab", "aabaaabb", "aa\naab\nabb", "baa\nbaab", "aa\u3042aab", "\u3042aaabbab", "a".repeat(40) + "\n" + "a".repeat(40) + "bb");

const describe = match => match && match.index + " " + JSON.stringify(match);
function check(source, flags) {
    const regExp = new RegExp(source, flags + "g");
    const sticky = new RegExp(source, flags + "y");
    for (const subject of subjects) {
        for (const start of [0, 1]) {
            const expected = tryEachStart(sticky, subject, start);
            regExp.lastIndex = start;
            shouldBe(describe(regExp.exec(subject)), describe(expected), regExp, subject);
            regExp.lastIndex = start;
            shouldBe(regExp.test(subject), !!expected, regExp, subject);
        }
    }
}

for (const front of ["", "a", "[ab]", "^", "\\B"]) {
    for (const run of ["a*", "a+", "[^b]*", "a*?", ".*?", "(a*?)", "(?:(.+?)a)"]) {
        for (const rest of ["b", "bb", "b$", "b(?<=aab)", "b(a|\n)?a*b"])
            check(front + run + rest, "m");
    }
}

// A later start has a chance.
check("(a*)b\\1$", "");
check("(a*?)b\\1$", "");
check("a*b|a\n", "");
check("a\n|a*?b", "");
check("(?:a*b|a\n)", "");
check("(?:a*b)?a\n", "");
check("(?!a*b)a\n", "");
check("^b|a*bb", "");
check(".*a*?bb.*", "");
shouldBe(/a{0,5000}b/.exec("a".repeat(5001) + "b").index, 1, "a run with a bound", "");
shouldBe(/a{0,5000}?b/.exec("a".repeat(5001) + "b").index, 1, "a lazy run with a bound", "");

// Nothing polls, so these would take minutes if they tried each start.
if (jscOptions().useRegExpJIT) {
    const length = 1 << 20;
    const polledBefore = $vm.regExpLinearEngineCounts().overBudget;
    for (const end of ["\nab", "\u3042\nab"]) {
        const subject = "a".repeat(length) + end;
        for (const regExp of [/a*b/, /[ac]+b/, /a*?b/, /(.+?)b/, /(?:a([ac]*b))/]) {
            shouldBe(regExp.exec(subject).index, subject.length - 2, regExp, subject);
            shouldBe(subject.search(regExp), subject.length - 2, regExp, subject);
        }
    }
    shouldBe($vm.regExpLinearEngineCounts().overBudget, polledBefore, "polled matches", "");

    // These skip nothing, so they have to pay.
    const subject = "a".repeat(1000) + "\u3042";
    for (const regExp of [/.*b/, /.*?b/u]) {
        const before = $vm.regExpLinearEngineCounts().overBudget;
        shouldBe(regExp.exec(subject), null, regExp, subject);
        shouldBe($vm.regExpLinearEngineCounts().overBudget, before + 1, regExp, subject);
    }
}
