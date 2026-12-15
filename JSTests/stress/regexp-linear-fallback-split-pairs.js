//@ requireOptions("--regExpLinearEngineTimeShare=0.5")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Backtracking finds \B inside each surrogate pair and starts over behind it. Each search takes linear time, and together they take minutes.

load("./resources/regexp-time-limit.js", "caller relative");

function check(regExp, subject, index) {
    const actual = [regExp.exec(subject)?.index ?? -1, subject.search(regExp)];
    if (actual[0] !== index || actual[1] !== index)
        throw new Error(`${regExp}: expected ${index} but got ${actual}`);
}

const subject = "a\u{1f600}".repeat(180000) + "aa";
check(/(?=.*)x|(\B)/u, subject, subject.length - 1);
check(/.*(^)x|\B/u, subject, subject.length - 1);

// A flat program starts over when a run meets a pair. If it first went on as if the run ended there, each match would loop to the end.
const pairs = "a\u{1f600}".repeat(200000);
for (const [regExp, lengthLeft] of [[/a(?:\u{1f600}a.?)*/gu, 0], [/a(?:(?=([^a]*))\1\u{1f600}a)*/gu, 400000]]) {
    if (pairs.replace(regExp, "").length !== lengthLeft)
        throw new Error(`${regExp} did not leave ${lengthLeft} units`);
}
shouldNotHaveTakenMinutes();
