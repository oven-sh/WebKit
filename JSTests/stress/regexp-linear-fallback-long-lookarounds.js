//@ requireOptions("--regExpLinearEngineTimeShare=0.5")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("table", "--useRegExpLinearAutomata=0")

// Each match reads the rest of the subject in a lookahead that captures. The engines are faster or slower at that by large factors.

load("./resources/regexp-time-limit.js", "caller relative");

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(`${what}: expected ${expected} but got ${actual}`);
}

// The sum of the lengths of the captures, and the number of matches.
function matchAll(regExp, subject) {
    let count = 0;
    let length = 0;
    for (let match; match = regExp.exec(subject); ++count)
        length += match[1]?.length ?? 0;
    return `${count} ${length}`;
}

// Paths through the table meet only after as many matches as the count, and the table has to compute most of itself again for each.
const words = "ab".repeat(6000);
function sumOfLastLengths(k) {
    let sum = 0;
    for (let rest = 0; rest < words.length; ++rest)
        sum += rest % k || (rest && k);
    return sum;
}
shouldBe(matchAll(/\w(?=(.{1,3000})*$)/g, words), `${words.length} ${sumOfLastLengths(3000)}`, "long counted group");
shouldBe(matchAll(/\w(?=(.{1,300})*$)/g, words), `${words.length} ${sumOfLastLengths(300)}`, "short counted group");

// Backtracking serves these best, whether or not they ask for the captures.
const lastWords = /\w(?=((?:\w{997})*)(\w*)$)/g;
for (let i = 1; i <= words.length; ++i) {
    const match = i % 1000 < 900 && lastWords.exec(words);
    if (match ? match[2].length !== (words.length - i) % 997 || match[1].length + match[2].length !== words.length - i : !lastWords.test(words))
        throw new Error(`match ${i}: ${match && match[2].length}`);
    if (lastWords.lastIndex !== i)
        throw new Error(`match ${i} ends at ${lastWords.lastIndex}`);
}
shouldBe(lastWords.test(words), false, "behind the last match");

// The stack of the JIT's code does not hold so many iterations.
const run = "a".repeat(80000);
shouldBe(matchAll(/a(?=(?:(a)|b)*$)/g, run), `${run.length} ${run.length - 1}`, "many iterations");
const row = ',"a"'.repeat(25000);
shouldBe(row.split(/,(?=(?:[^"]*("[^"]*"))*[^"]*$)/).length, 50001, "split");

shouldNotHaveTakenMinutes();
