//@ requireOptions("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1", "--regExpHeadStart=0")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")

// Global searches that are hard for the non-backtracking engine, or hard to notice. It has to make most of their matches.

load("./resources/regexp-linear-counts.js", "caller relative");
load("./resources/regexp-time-limit.js", "caller relative");

function nextMatches(regExp, subject, count) {
    for (let i = 0; i < count; ++i) {
        if (!regExp.exec(subject))
            throw new Error(`${regExp}: only ${i} matches`);
    }
}

function check(regExp, count, subjectOf) {
    shouldBeAnswered(regExp, scale => {
        regExp.lastIndex = 0;
        nextMatches(regExp, subjectOf(scale), count * scale);
    }, scale => count * scale / 2);
}

// The first match costs the table many times what backtracking takes for one, and the others little.
const lookingAheadThrough = count => new RegExp(`9(?=((?:${Array.from({ length: count }, (_, i) => String.fromCharCode(0xa0 + i)).join("|")}|9)*))`, "g");
check(/<(\w+)>.*?<\/\1>/g, 500, scale => "<a><b></b>".repeat(600 * scale));
check(/(.)(?=.*\1)/g, 500, scale => "ab".repeat(2000 * scale));
check(lookingAheadThrough(64), 500, scale => "9".repeat(3000 * scale));
check(/(.).*\1;|!/g, 300, scale => Array.from({ length: 16000 * scale }, (_, i) => String.fromCharCode(65 + i % 28) + (i % 50 ? "" : "!")).join("") + "-;");

// The same where no match reads a large part of the subject.
check(/(.)(?=.*\1)/g, 500, scale => "ab".repeat(2000 * scale).padEnd(24000 * scale, "\n"));
check(lookingAheadThrough(20), 1500, scale => `${"9".repeat(1000 * scale)}\n`.repeat(20));

// Lazy runs that read far behind the start.
for (const regExp of [/a(?<=(?=.*)^.*?)!|a/g, /a(?<=(?=.*)^-*?a*)!|a/g])
    check(regExp, 500, scale => "-".repeat(40000) + "a".repeat(500 * scale));

// Backtracking drops the first alternative, but an automaton follows it to the end of the subject, in each match.
{
    const word = "x" + "a".repeat(30);
    const count = 5000;
    const subject = "-" + word.repeat(count) + " ".repeat(16000000);
    const regExp = /x(?:[^]{2})*(^)y|x(?:a+)+b|x/g;
    for (let i = 0; i < count; ++i) {
        if (!regExp.test(subject) || regExp.lastIndex !== word.length * i + 2)
            throw new Error(`match ${i} ends at ${regExp.lastIndex}`);
        "-xaaaaaaaa".search(regExp);
    }
}

// Backtracking is faster at many matches, and then only the automata can help: the table of this pattern and subject would take too long to fill.
{
    const regExp = /a(?=(.*)$)|<b*b*b*b*c|=|x{1,12000}y/gm;
    nextMatches(regExp, `${"a".repeat(1500)}\n`.repeat(6) + `<${"b".repeat(3000)}=`.padEnd(400000, "-"), 9001);
}

// Two searches alternate, behind others that have ended unnoticed.
{
    const regExp = /a*b|a/g;
    globalThis.subjectsKeptAlive = [..."-+=~#%&;:"].map(end => "a".repeat(20000) + end);
    for (const subject of subjectsKeptAlive)
        subject.matchAll(regExp).take(5000).toArray();
    shouldBeAnswered("alternating searches", scale => {
        const subjects = ["a".repeat(3000 * scale), "a".repeat(3001 * scale)];
        for (let i = regExp.lastIndex = 0; i < 2000 * scale; ++i)
            nextMatches(regExp, subjects[i & 1], 1);
    }, scale => 1500 * scale);
}

// Cheap matches in many other long subjects do not take the place of a search that goes on.
{
    const regExp = /a*c|a/g;
    const others = Array.from({ length: 12 }, (_, i) => "a".repeat(400).padEnd(9900 - i));
    shouldBeAnswered("between cheap matches", scale => {
        const subject = "a".repeat(10000 * scale);
        for (let i = 1; i <= 200 * scale; ++i) {
            regExp.lastIndex = i;
            nextMatches(regExp, subject, 1);
            for (const other of others) {
                regExp.lastIndex = 1;
                regExp.exec(other);
            }
        }
    }, scale => 100 * scale);
}

shouldNotHaveTakenMinutes();
