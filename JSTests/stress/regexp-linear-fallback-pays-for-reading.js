//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")

// Backtracking drops the first alternative, but an automaton follows it to the end of the subject.
// Each match is a little over budget, so this takes minutes if the automaton reads for free.

load("./resources/regexp-time-limit.js", "caller relative");

const count = 5000;
const subject = "-" + "xaaaaaaaa".repeat(count) + " ".repeat(16000000);
const regExp = /x(?:[^]{2})*(^)y|x(?:a+)+b|x/g;
for (let i = 0; i < count; ++i) {
    if (!regExp.test(subject) || regExp.lastIndex !== 9 * i + 2)
        throw new Error(`match ${i} ends at ${regExp.lastIndex}`);
    // A short subject in between must not make it any cheaper.
    "-xaaaaaaaa".search(regExp);
}
shouldNotHaveTakenMinutes();
