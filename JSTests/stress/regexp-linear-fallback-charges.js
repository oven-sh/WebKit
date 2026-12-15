//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Asks whether a match goes over budget instead of how long it takes, so a short subject is enough to notice a charge that is missing.

function countOf(name, action) {
    const before = $vm.regExpLinearEngineCounts()[name];
    action();
    return $vm.regExpLinearEngineCounts()[name] - before;
}

function isOverBudget(regExp, subject, start = 0) {
    regExp.lastIndex = start;
    return !!countOf("overBudget", () => regExp.exec(subject));
}

// Another alternative and the end of the subject keep the search from skipping starts.
function shouldPay(source, flags, subject) {
    if (!isOverBudget(new RegExp(`${source}|!`, flags), `${subject}\n0-;`))
        throw new Error(`/${source.slice(0, 50)}/${flags} stayed within its budget`);
}

const letters = "a".repeat(400);
const pairs = "\u{1f600}".repeat(400);

// The engines have code of their own for each kind of atom, quantifier and direction.
for (const [atom, flags] of [["a", ""], ["a", "i"], ["[ab]", ""], ["\u{1f600}", "u"], ["[\u{1f600}\u{1f601}]", "u"], ["[\u{1f600}\u{20000}]", "u"], ["[a\u{1f600}]", "u"]]) {
    for (const quantifier of ["*", "*?", "{0,100}", "{0,100}?", "{100}"]) {
        const run = atom + quantifier;
        for (const source of [`.?${run}\\d`, `(?<=${run}\\d${run})`])
            shouldPay(source, flags, flags === "u" ? pairs : letters);
    }
}
for (const flags of ["", "u"]) {
    for (const { source } of [/.(?:..)*\d/, /.(?:..)*?\d/, /(?:..){100}\d/, /(?=.*).\d/, /(?=(?:..)*).\d/, /(?:.(?=.*\n))+/, /(.)\1*\d/, /^(.{100}).*?\1\d/, /^(.{100}).*?(?<=\d\1)/])
        shouldPay(source, flags, flags ? pairs : letters);
}

// A lazy run looks ahead for what follows it, when it begins and when it goes on.
shouldPay(/.?.*?[\n-]-/.source, "", letters);
shouldPay(/.?b.*?c\b/.source, "", "bc".repeat(20) + letters.repeat(5) + "\nc");

// Alternatives that fail at once, with and without a first character to dispatch on.
for (const first of ["[ab]", "."])
    shouldPay(`(?:${Array.from({ length: 200 }, (_, i) => `${first}\\b.{${i % 10}}`).join("|")})\\s*;`, "", letters);

// These need a budget although they begin with ^.
for (const { source } of [/^a*a*\d/, /^(?:a*a){2}\d/, /^a*(?=a*\d)/, /^(a*)\1\d/, /^(?<n>a*)\k<n>\d/])
    shouldPay(source, "", letters);
shouldPay(/^.?\s*\d/.source, "m", "\n".repeat(400) + "--");

// To read the subject once is within budget. What a match reads beyond its end counts only if other matches came before it.
const words = "lorem ipsum, ".repeat(300) + "x=1;";
for (const [regExp, start, expected] of [[/,? *x/g, 0, false], [/.*x/g, 1, false], [/;(?<=<.*)/g, words.length - 1, false], [/\w(?=.*;)/g, 0, false], [/\w(?=.*;)/g, 1, true]]) {
    if (isOverBudget(regExp, words, start) !== expected)
        throw new Error(`${regExp} from ${start} was ${expected ? "within" : "over"} budget`);
}

// The linear engine gets the steps that backtracking has wasted. They soon pay for a table, but not for compiling a long source or a large count.
const matchesBeforeTable = countOf("overBudget", () => letters.repeat(50).replace(/a*b|(a)/g, "$1"));
if (matchesBeforeTable > 20)
    throw new Error(`${matchesBeforeTable} matches of a search were over budget`);
for (const costly of ["xy".repeat(2000), "x{1,100000}"]) {
    if (countOf("answeredByLinearEngine", () => shouldPay(`.?a*\\d|${costly}`, "", letters.slice(0, 100))))
        throw new Error(`${costly.slice(0, 20)} was compiled`);
}
