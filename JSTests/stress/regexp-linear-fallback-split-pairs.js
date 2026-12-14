//@ runDefault
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Backtracking finds \B inside each surrogate pair and starts over behind it. Each search is within its budget, and together they take minutes.

function check(regExp, subject, index) {
    const actual = [regExp.exec(subject)?.index ?? -1, subject.search(regExp)];
    if (actual[0] !== index || actual[1] !== index)
        throw new Error(`${regExp}: expected ${index} but got ${actual}`);
}

const subject = "a\u{1f600}".repeat(180000) + "aa";
check(/(?=.*)x|(\B)/u, subject, subject.length - 1);

for (let count = 15; count < 20; ++count) {
    // Only the first gives the non-backtracking engine a turn.
    for (const regExp of [/.*x|\B/u, /\B/u, /(x)\1|\B/u]) {
        check(regExp, "a\u{1f600}".repeat(count), 3 * count);
        check(regExp, "a\u{1f600}".repeat(count) + "a", -1);
    }
}
