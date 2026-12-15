//@ requireOptions("--useRegExpLinearEngineClock=0", "--regExpStepsPerSliceForTesting=4", "--regExpLinearEngineTimeShare=100", "--regExpLinearMemoryLimit=0")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// A poll can come at the end of the stack. Each match empties the matcher of the one before, so it has to compile there.

load("./resources/regexp-linear-counts.js", "caller relative");

const hard = "(?:a+)+[bc]";
const regExps = [
    new RegExp(`^(?:${hard}|${"(?=a".repeat(8)}${")".repeat(8)}a+!)`),
    new RegExp(`^(?:${hard}|(a)${"(?=\\1".repeat(8)}${")".repeat(8)}a+!)`),
    new RegExp(`^(?:${hard}|a+!|${"(?:xyz".repeat(100)}${")".repeat(100)})`),
];
const subject = "a".repeat(10) + "!";

let wrongAnswers = 0;
function matchAll() {
    for (let i = 0; i < regExps.length; ++i) {
        // Backtracking can run out of stack as well.
        const match = regExps[i].exec(subject);
        if (match && match[0] !== subject)
            ++wrongAnswers;
    }
}
matchAll();
matchAll();

let framesFromEnd = 0;
(function descend() {
    try {
        descend();
    } catch { }
    if (++framesFromEnd < 1000 && !(framesFromEnd % 20))
        matchAll();
})();
shouldBeWithin(wrongAnswers, 0, 0, "wrong answers");

// A pattern that it had no stack for is not declined for good.
shouldBeWithin(countsOf(matchAll).answeredByLinearEngine, 3, 3, "answers with all of the stack");
