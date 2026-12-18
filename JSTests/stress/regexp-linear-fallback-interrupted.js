//@ requireOptions("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=0.1", "--regExpStepsPerSliceForTesting=16")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("no-sample-timer", "--useRegExpSampleTimer=0")
//@ run("refused-sample-timer", "--refuseRegExpSampleTimerForTesting=1")
//@ run("no-racer-thread", "--useRegExpRacerThread=0")
//@ run("table", "--useRegExpJIT=0", "--useRegExpFlatProgram=0", "--useRegExpLinearAutomata=0")
//@ run("collect-continuously", "--collectContinuously=1", "--useRegExpSampleTimer=0")

// Either engine can win these races, and the other is stopped in the middle of its match. Nothing of that must leak into the next.

load("./resources/regexp-linear-counts.js", "caller relative");

let seed = 1;
const random = n => ((seed = Math.imul(seed, 1103515245) + 12345) >>> 16) % n;

function matchFrom(regExp, subject, start, needsCaptures) {
    regExp.lastIndex = start;
    return JSON.stringify([needsCaptures ? regExp.exec(subject)?.indices : regExp.test(subject), regExp.lastIndex]);
}

// These take some time and fail. A flat program soon gets past the first with its table of failed searches, for which the count of the second is too large.
const firstAlternatives = [".?.?.?.?.?.?.?.?.?.?.?.?\\b\\B"];
if (jscOptions().useRegExpFlatProgram && !jscOptions().useRegExpJIT)
    firstAlternatives.push(`(?:${firstAlternatives[0]}){1,100000}`);

function check({ source, flags }, pieces) {
    const parts = Array.from({ length: 10 }, () => pieces[random(pieces.length)].repeat(1 + random(70)) + "-");
    // They have the same length, and come to the addresses of each other.
    const subjectOf = turn => [...parts.slice(turn), ...parts.slice(0, turn), "!!"].join("");
    for (const regExp of firstAlternatives.flatMap(first => Array.from("gy", flag => new RegExp(`${first}|${source}`, flags + flag + "d")))) {
        const results = new Map;
        let subject, turn;
        for (let i = 0, raced = 0; raced < 30; ++i) {
            if (!(i % 5))
                subject = subjectOf(turn = random(3));
            const start = 1 + random(4) * (subject.length >> 2), needsCaptures = random(2);
            let result;
            raced += countsOf(() => result = matchFrom(regExp, subject, start, needsCaptures)).raced + 1 / 200;
            const expected = results.getOrInsert(`${turn} ${start} ${needsCaptures}`, result);
            if (result !== expected)
                throw new Error(`${regExp} from ${start}: ${expected}, then ${result}`);
        }
    }
}

const { raced } = countsOf(() => {
    check(/(?:(a)|(b)|(-))*!/, ["a", "b", "ab", "="]);
    check(/(?=((?:\w\w?-?)*))(?<=((?:[a-]b?)*))[a!]/, ["a", "ab", "="]);
    check(/(\w)(?:(?=(\w*))[\w-])*?(?=.?\1)\2-=|!/, ["a", "b", "ab", "="]);
    check(/(\w*)-.*\1-/, ["a", "b", "ab"]);
    check(/(?=(.*)-(.*?)!)(?<=^(.*?)-?([^-]*))(.*?)[-!]/u, ["\u{1f600}", "\u{1f600}a"]);
});
shouldBeWithin(raced, 10, Infinity, "races");
