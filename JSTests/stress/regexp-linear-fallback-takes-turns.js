//@ runDefault
//@ run("image", "--useRegExpImageMode=1")

// Which engine gets the matches of a global search. It counts them, so a search need not run until its time would show.

function nextMatches(regExp, subject, count) {
    const before = $vm.regExpLinearEngineCounts();
    for (let i = 0; i < count; ++i) {
        if (!regExp.exec(subject))
            throw new Error(`${regExp}: only ${i} matches`);
    }
    const counts = $vm.regExpLinearEngineCounts();
    for (const name in counts)
        counts[name] -= before[name];
    return counts;
}

function shouldBeWithin(actual, least, most, what) {
    if (!(actual >= least && actual <= most))
        throw new Error(`${what}: expected ${least} to ${most} but got ${actual}`);
}

// The first match costs the table many times what backtracking wastes on one, and the others little.
const lookingAheadThrough = count => new RegExp(`9(?=((?:${Array.from({ length: count }, (_, i) => String.fromCharCode(0xa0 + i)).join("|")}|9)*))`, "g");
shouldBeWithin(nextMatches(/<(\w+)>.*?<\/\1>/g, "<a><b></b>".repeat(600), 500).overBudget, 1, 250, "unclosed tags");
shouldBeWithin(nextMatches(/(.)(?=.*\1)/g, "ab".repeat(2000), 500).overBudget, 1, 250, "repeated characters");
shouldBeWithin(nextMatches(lookingAheadThrough(64), "9".repeat(3000), 500).overBudget, 1, 250, "wide lookahead");
// The same where no match reads a large part of the subject.
shouldBeWithin(nextMatches(/(.)(?=.*\1)/g, "ab".repeat(2000).padEnd(24000, "\n"), 500).overBudget, 1, 250, "repeated characters in a line");
shouldBeWithin(nextMatches(lookingAheadThrough(20), `${"9".repeat(1000)}\n`.repeat(20), 1500).stepsOfLinearEngine, 1, 6e6, "wide lookahead in lines");

// Backtracking is faster at these matches. The table is still tried now and then.
{
    const regExp = /a(?=(.){1,200})|b(?=.*$)/g;
    const subject = `bb${"a".repeat(14000)}b`.padEnd(17000, "-");
    nextMatches(regExp, subject, 4002);
    shouldBeWithin(nextMatches(regExp, subject, 10000).answeredByLinearEngine, 8, 1000, "table behind many losses");
    shouldBeWithin(nextMatches(regExp, subject, 1).overBudget, 1, 1, "a match that needs more than those before");
}

// The automata lose many matches, and then only they can help: the table of this pattern and subject would take too long to fill.
// Image mode can run it as a flat program, whose own table of failed searches answers first.
if (!jscOptions().useRegExpImageMode) {
    const regExp = /a(?=(.*)$)|<b*b*b*c|=|x{1,12000}y/gm;
    const subject = `${"a".repeat(1500)}\n`.repeat(6) + `<${"b".repeat(170)}=`.padEnd(400000, "-");
    nextMatches(regExp, subject, 9000);
    shouldBeWithin(nextMatches(regExp, subject, 1).answeredByLinearEngine, 1, 1, "automata behind many losses");
}

// Each match reads a few hundred characters once, and no two paths through the table meet.
shouldBeWithin(nextMatches(/a(?=(.{1,300}))/g, "a".repeat(8300), 8000).stepsOfLinearEngine, 1, 4e6, "windows");

// The texts are many, so the subject is left to backtracking. No match has to be made twice from then on.
shouldBeWithin(nextMatches(/\b(\w+)\b(?=.*\b\1\b)/g, Array.from({ length: 2000 }, (_, i) => "w" + i % 1000).join(" "), 1000).overBudget, 1, 700, "many texts");

// Searches in longer subjects have ended unnoticed. They do not keep their places from two that alternate.
{
    const regExp = /a*b|a/g;
    globalThis.subjectsKeptAlive = [..."-+="].map(filler => "a".repeat(400).padEnd(10000, filler));
    for (const subject of subjectsKeptAlive)
        subject.replace(regExp, "");
    const subjects = ["a".repeat(3000), "a".repeat(3001)];
    let overBudget = 0;
    for (let i = 0; i < 500; ++i)
        overBudget += nextMatches(regExp, subjects[i & 1], 1).overBudget;
    shouldBeWithin(overBudget, 1, 250, "behind searches that are over");
}

// Cheap matches in many other long subjects do not take the place of a search that goes on.
{
    const regExp = /a*c|a/g;
    const subject = "a".repeat(10000);
    const others = Array.from({ length: 12 }, (_, i) => "a".repeat(400).padEnd(9900 - i));
    let overBudget = 0;
    for (let i = 1; i <= 200; ++i) {
        regExp.lastIndex = i;
        overBudget += nextMatches(regExp, subject, 1).overBudget;
        for (const other of others) {
            regExp.lastIndex = 1;
            regExp.exec(other);
        }
    }
    shouldBeWithin(overBudget, 1, 100, "between cheap matches");
}
