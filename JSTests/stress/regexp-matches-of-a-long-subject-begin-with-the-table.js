//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// Every match of this pattern ends on its line, but takes so many ways that only the table of failed searches finds it in time. What one match costs must not grow with the subject, or a loop over
// all of them would take minutes.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const pattern = "(?:a|ab|b|ba)+#";
const hard = "ab".repeat(40);
const easy = "ab#\n".repeat(20000);

function countByHand(regExp, subject) {
    let count = 0;
    regExp.lastIndex = 0;
    while (regExp.exec(subject))
        ++count;
    return count;
}

// Hard places all over a long subject.
{
    const subject = (hard + "-\n" + hard + "#\n" + "-".repeat(1800) + "\n").repeat(500);
    const regExp = new RegExp(pattern, "g");
    shouldBe(subject.match(regExp).length, 500, "match()");
    shouldBe(countByHand(regExp, subject), 500, "exec()");
    shouldBe([...subject.matchAll(regExp)].at(-1).index, subject.length - 1802 - 81, "matchAll()");
    shouldBe(subject.replace(regExp, "").length, subject.length - 500 * 81, "replace()");
}

// One hard place and then many easy ones, and the same subject the other way round.
for (const subject of [hard + "-\n" + easy, easy + hard + "-\n"]) {
    const regExp = new RegExp(pattern, "g");
    shouldBe(countByHand(regExp, subject), 20000, "easy matches");
    shouldBe(subject.match(regExp).length, 20000, "easy matches of match()");
    // Another subject of the same length, and one of another length.
    shouldBe(countByHand(regExp, "-".repeat(subject.length - 3) + "ab#"), 1, "another subject");
    shouldBe(countByHand(regExp, "-".repeat(subject.length)), 0, "a subject without a match");
    shouldBe(countByHand(regExp, hard + "#" + hard + "-"), 1, "a short subject");
    shouldBe(countByHand(regExp, subject), 20000, "easy matches again");
}

// With a surrogate pair, and with a back reference.
shouldBe(("\u{1f600}" + hard + "-\n" + hard + "#\n").repeat(200).match(new RegExp(pattern, "gu")).length, 200, "pairs");
shouldBe((hard.slice(0, 24) + "-\n" + hard.slice(0, 24) + "#\n").repeat(200).match(/(?:(a|b)|ab|ba|\1)+#/g).length, 200, "a back reference");
