//@ runDefault("--useRegExpJIT=0")

// Backtracking drops the first alternative, but an automaton follows it to the end of the subject.
// Each match is a little over budget, so this takes minutes if the automaton reads for free.

const count = 10000;
const subject = "-" + "xaaaaaa".repeat(count) + " ".repeat(16000000);
const regExp = /x(?:[^]{2})*(^)y|x(?:a+)+b|x/g;
for (let i = 0; i < count; ++i) {
    if (!regExp.test(subject) || regExp.lastIndex !== 7 * i + 2)
        throw new Error(`match ${i} ends at ${regExp.lastIndex}`);
}
