//@ requireOptions("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1", "--regExpLinearMemoryLimit=0")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("no-racer-thread", "--useRegExpRacerThread=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// A race can begin at the end of the stack. Each match drops the matcher of the one before, so without a thread it has to compile there.

load("./resources/regexp-linear-counts.js", "caller relative");

const hard = "(?:a+)+[bc]";
const regExps = [
    new RegExp(`^(?:${hard}|${"(?=a".repeat(8)}${")".repeat(8)}a+!)`),
    new RegExp(`^(?:${hard}|(a)${"(?=\\1".repeat(8)}${")".repeat(8)}a+!)`),
    new RegExp(`^(?:${hard}|a+!|${"(?:xyz".repeat(100)}${")".repeat(100)})`),
];
let subject = "a".repeat(18) + "!";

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

// A pattern that it had no stack for is not declined for good. In a short subject, the table of a flat program has the answer first.
shouldBeAnswered("with all of the stack", scale => {
    subject = "a".repeat(60 * scale * scale) + "!";
    matchAll();
}, () => 3);
