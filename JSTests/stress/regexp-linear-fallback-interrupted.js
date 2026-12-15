//@ requireOptions("--useRegExpLinearEngineClock=0", "--regExpStepsPerSliceForTesting=16")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("table", "--useRegExpJIT=0", "--useRegExpLinearAutomata=0")

// Backtracking ends many of these matches while the other engine is in the middle of them. What that has must not leak into the next.

load("./resources/regexp-linear-counts.js", "caller relative");

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

let seed = 1;
const random = n => ((seed = Math.imul(seed, 1103515245) + 12345) >>> 16) % n;

function matchFrom(regExp, subject, start, needsCaptures) {
    regExp.lastIndex = start;
    return [needsCaptures ? regExp.exec(subject)?.indices : regExp.test(subject), regExp.lastIndex];
}

function check({ source, flags }, pieces) {
    const subject = Array.from({ length: 10 }, () => pieces[random(pieces.length)].repeat(1 + random(70)) + "-").join("") + "!!";
    for (const flag of "gy") {
        const regExp = new RegExp(source, flags + flag + "d");
        const declined = new RegExp(`${source}|\\0${"(?=x".repeat(9)}${")".repeat(9)}`, regExp.flags);
        const counts = countsOf(() => {
            for (let i = 0, start = 1; i < 1000; ++i) {
                start = random(8) ? start : 1 + random(subject.length - 2);
                const needsCaptures = random(2);
                shouldBe(matchFrom(regExp, subject, start, needsCaptures), matchFrom(declined, subject, start, needsCaptures), `${regExp} from ${start}`);
            }
        });
        shouldBeWithin(counts.answeredByLinearEngine, 1, 999, regExp);
    }
}

check(/(?:(a)|(b)|(-))*!/, ["a", "b", "ab", "="]);
check(/(?=((?:\w\w?-?)*))(?<=((?:[a-]b?)*))[a!]/, ["a", "ab", "="]);
check(/(\w)(?:(?=(\w*))[\w-])*?(?=.?\1)\2-=|!/, ["a", "b", "ab", "="]);
check(/(\w*)-.*\1-/, ["a", "b", "ab"]);
check(/(?=(.*)-(.*?)!)(?<=^(.*?)-?([^-]*))(.*?)[-!]/u, ["\u{1f600}", "\u{1f600}a"]);
