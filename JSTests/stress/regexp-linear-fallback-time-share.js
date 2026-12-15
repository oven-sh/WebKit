//@ requireOptions("--useRegExpLinearEngineClock=0", "--regExpStepsPerSliceForTesting=64", "--useDFGJIT=0")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")

// The non-backtracking engine takes no more than its share of the time, and wastes none of it. The DFG would fold some of the matches.

load("./resources/regexp-linear-counts.js", "caller relative");

const secondsOfSlice = 1.5e-6;
function partOfShare(action) {
    const counts = countsOf(action);
    return counts.secondsOfLinearEngine / (counts.slicesOfBacktracking * secondsOfSlice * jscOptions().regExpLinearEngineTimeShare);
}

function repeat(count, action) {
    for (let i = 0; i < count; ++i)
        action(i);
}

const a = n => "a".repeat(n);

// Its first turn is the most expensive, and comes late.
shouldBeWithin(partOfShare(() => /(?:a|c)a*b\b/.test(a(300) + "bb")), 0, 0, "before the first turn");
/^(a+)+$/.test(a(30) + "!");

// It loses these.
const tags = Array.from({ length: 600 }, (_, i) => `<t${i}>`).join("") + "</t>";
const words = Array.from({ length: 1000 }, (_, i) => "w" + i % 500).join(" ");
shouldBeWithin(partOfShare(() => /<(\w+)>.*?<\/\1>/.test(tags)), 0.8, 1.05, "many texts");
shouldBeWithin(partOfShare(() => words.match(/\b(\w+)\b(?=.*\b\1\b)/g)), 0.8, 1.05, "many texts in many matches");
shouldBeWithin(partOfShare(() => /(?:a|c)a*b\b|(?:!{1,1000}){1,1000}/.test(a(1500) + "bb")), 0.3, 1.05, "too large");
shouldBeWithin(partOfShare(() => /(?:a|c)a*b\b|!\p{L}\p{N}\p{M}/u.test(a(500) + "bb")), 0, 0, "properties");
shouldBeWithin(partOfShare(() => /(?:a|c)a*b\b|![\w--\d]/v.test(a(500) + "bb")), 0, 0, "set operations");
shouldBeWithin(partOfShare(() => /(?:a|c)a*b\b|![[\w]\d]/v.test(a(500) + "bb")), 0, 0, "nested classes");
shouldBeWithin(partOfShare(() => /(?:a|c)a*b\b|![\[\w]--[\d]\\p/v.test(a(500) + "bb")), 0.3, 1.05, "none of these");

// One state of the automaton that captures would take several times the share.
const manyGroups = new RegExp(`^(?:.*.*[#%]|(?:${Array(400).fill("(a)").join("|")})a)`);
shouldBeWithin(partOfShare(() => manyGroups.exec(a(2000))), 0.3, 1.05, "large state");

// It goes on where it has stopped, so an attack ends when the share has paid for the steps.
for (const [regExp, subject, stepsPerCharacter] of [
    [/^(a+)+$/, a(40000) + "!", 2],
    [/^(?=(?=(a+)+$).)./, a(40000) + "!", 2],
    [/^(?:(a+)+b|(a*)!)/, a(40000) + "!", 8],
    [/(["'])(?=(?:a+)+\1)/, `"${a(2000)}'`, 200],
]) {
    const counts = countsOf(() => regExp.exec(subject));
    shouldBeWithin(counts.answeredByLinearEngine, 1, 1, regExp);
    shouldBeWithin(counts.stepsOfLinearEngine / subject.length, 1, stepsPerCharacter, regExp);
    shouldBeWithin(counts.stepsOfLinearEngine / counts.slicesOfBacktracking, 9, 16, regExp);
}

// Attacks that are too short to earn a turn earn one together, and what is left of it goes to the next. Also at the start of long subjects.
{
    const regExp = /^(?:(a+)+b|a+!)/;
    for (const subject of [a(30) + "!", (a(30) + "!").repeat(100000)]) {
        regExp.test(subject);
        shouldBeWithin(countsOf(() => repeat(200, () => regExp.test(subject))).slicesOfBacktracking / 200, 1, 20, "repeated attacks");
    }
    shouldBeWithin(countsOf(() => repeat(1000, () => /^(a+)+b$/.test(a(7) + "!b"))).answeredByLinearEngine, 500, 1000, "short attacks");
    shouldBeWithin(countsOf(() => /^(?:(a+)+c|a+!)/.test((a(30) + "!").repeat(100000))).slicesOfBacktracking, 1, 15000, "short attack in a long subject");
}

// A search that is not long for its subject gets an eighth.
shouldBeWithin(partOfShare(() => repeat(10, () => /(?:a|c)a*d\b|(!)\1?/.test((a(1000) + "!").padEnd(4000000)))), 0.05, 0.13, "long subject");

// A head start grows only if it saves time, and is over soon when the text has changed.
shouldBeWithin(countsOf(() => (a(20) + "-".repeat(20000)).repeat(20).replace(/(a+)+b|a+|-/g, "")).answeredByLinearEngine, 20, 4000, "few hard matches");
{
    const regExp = /(a+)+c|a+|-/g;
    const hard = (a(20) + " ").repeat(2000);
    const counts = countsOf(() => (hard + "-".repeat(100000)).replace(regExp, ""));
    shouldBeWithin(counts.overBudget, 1, 30, "hard matches first");
    shouldBeWithin(counts.answeredByLinearEngine, 2000, 15000, "easy matches behind them");

    // Matches in other subjects use it up too.
    for (regExp.lastIndex = 0; regExp.lastIndex < hard.length / 2;)
        regExp.test(hard);
    repeat(20000, () => "-".search(regExp));
    shouldBeWithin(countsOf(() => regExp.test(hard)).overBudget, 1, 1, "abandoned search");

    // They are slower while it lasts, so it does not grow for them.
    const easy = "-".repeat(2000);
    regExp.lastIndex = 0;
    shouldBeWithin(countsOf(() => (a(20) + " ").repeat(50).matchAll(regExp).forEach(() => easy.replace(regExp, ""))).overBudget, 50, 50, "easy matches in between");
}

// What it loses on a match that it cannot finish comes out of the share. Only an automaton reads to the end behind each "-".
const traps = (a(30) + "=".repeat(10) + " -").repeat(50) + " ".repeat(1000000);
shouldBeWithin(partOfShare(() => traps.matchAll(/(a+)+b|a+|=|-(?:[^]{2})*(^)y|-/g).take(600).toArray()), 0.1, 2, "lost head starts");

// No match earns what the next one takes, but backtracking is many times slower.
shouldBeWithin(countsOf(() => (a(10) + "!").padEnd(3000, "-").repeat(600).replace(/(a+)+d|a+!-*/g, "")).overBudget, 1, 300, "matches that end too soon");

// The table finishes a match that backtracking has ended, but the next does not wait for all of that.
{
    const regExp = /<(\w+)>.*?<\/\1>|(["'])(?:a+)+\2|!/g;
    const subject = `-${tags}!"${a(40)}'!`;
    regExp.lastIndex = 1;
    const slices = countsOf(() => regExp.test(subject)).slicesOfBacktracking;
    shouldBeWithin(countsOf(() => regExp.test(subject)).slicesOfBacktracking / slices, 0, 2, "behind a match that it has lost");
    shouldBeWithin(regExp.lastIndex, subject.length, subject.length, "its end");
}

// Nothing of the match that it drops is left, here of a lookahead.
for (const count of [1000, 1100, 1200]) {
    const last = `"${a(40)}'`;
    const matches = `bc!${"bc".repeat(count)}!${last}`.match(/(?=((?:bc){1,100}|["']))\1(?:!|(?:a+)+\1|a+')/g);
    shouldBeWithin(matches.indexOf(last), 2, 2, "behind a dropped match");
}
