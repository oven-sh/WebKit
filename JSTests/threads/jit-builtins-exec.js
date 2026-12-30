//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// Three threads call exec() of one RegExp in optimized code, and compare with the function itself on a copy.
const long = "ab" + " ".repeat(17000) + "abb";
const subjects = [() => "abb ab", () => "x", () => "", () => "a\u{1f600}ab", () => long, () => long.slice(1, 40), i => "ab, in a rope with " + i];
// With the string, the integers are not stored as doubles, which would all take the slow path.
const starts = [0, 1, 2, 3, 4, 6, 7, 17002, 1e6, -1, 0.5, "1"];

function callExec(regExp, subject) {
    return regExp.exec(subject);
}
noInline(callExec);
noDFG(callExec);

function outcome(exec, regExp, subject, start) {
    callExec(/none/, "none");
    regExp.lastIndex = start;
    const match = exec(regExp, subject);
    return JSON.stringify([match, match?.index, match?.input.length, match?.groups, match?.indices, regExp.lastIndex, RegExp.lastMatch, RegExp.$1]);
}
noInline(outcome);
noDFG(outcome);

let sources = 0;
function check(regExp, receiver) {
    const steps = [0, 1, 2].map(() => {
        const copy = new RegExp(regExp), last = { isInTier: false };
        const exec = new Function("R", "last", `const constant = R; /* ${++sources} */ return (argument, subject) => {
            const match = ${receiver}.exec(subject);
            last.isInTier = currentTier() >= requiredTier;
            return match;
        }`)(regExp, last);
        noInline(exec);
        return i => {
            for (let warm = 0; warm < 100 && !last.isInTier; ++warm)
                exec(regExp, "ab");
            const subject = subjects[i % subjects.length], start = starts[i % starts.length];
            shouldBe(outcome(exec, regExp, subject(i), start), outcome(callExec, copy, subject(i), start));
            return last.isInTier;
        };
    });
    raceOptimized(400, ...steps);
}

for (const regExp of [/a(b+)|(x)/y, /a(b*)/g, /(b)\s/, /ab/g, /(?<one>.)b?/duy]) {
    for (const receiver of ["constant", "argument"])
        check(regExp, receiver);
}
$vm.haveABadTime(globalThis);
check(/a(b)?/y, "constant");
