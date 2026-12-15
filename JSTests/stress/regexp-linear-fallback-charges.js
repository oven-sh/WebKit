//@ requireOptions("--regExpStepsPerSliceForTesting=512", "--regExpLinearEngineTimeShare=0.25")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Asks whether a match polls instead of how long it takes, so a short subject is enough to notice a charge that is missing.

function polls(regExp, subject) {
    const before = $vm.regExpLinearEngineCounts().slicesOfBacktracking;
    regExp.exec(subject);
    return $vm.regExpLinearEngineCounts().slicesOfBacktracking > before;
}

// Another alternative and the end of the subject keep the search from skipping starts.
function shouldPay(source, flags, subject) {
    if (!polls(new RegExp(`${source}|!`, flags), `${subject}\n0-;`))
        throw new Error(`/${source.slice(0, 50)}/${flags} did not poll`);
}

const letters = "a".repeat(400);
const pairs = "\u{1f600}".repeat(400);

// The engines have code of their own for each kind of atom, quantifier and direction.
for (const [atom, flags] of [["a", ""], ["a", "i"], ["[ab]", ""], ["\u{1f600}", "u"], ["[\u{1f600}\u{1f601}]", "u"], ["[\u{1f600}\u{20000}]", "u"], ["[a\u{1f600}]", "u"]]) {
    const subject = flags === "u" ? pairs : letters;
    for (const quantifier of ["*", "*?", "{0,5000}", "{0,5000}?"]) {
        const run = atom + quantifier;
        for (const source of [`.?${run}\\d`, `.?${run};`, `.?${run}$`, `(?=${run}\\n)\\b\\B`, `(?<=${run}\\d${run})`, `(?<=^${run})\\b\\B`])
            shouldPay(source, flags, subject);
    }
    // Also a count that is never reached.
    const filler = "-".repeat(10000);
    shouldPay(`.?${atom}{5000}`, flags, subject + filler + subject.repeat(13));
    shouldPay(`(?<=${atom}{5000})`, flags, filler + subject.repeat(3));
}
for (const flags of ["", "u"]) {
    for (const { source } of [/.(?:..)*\d/, /.(?:..)*?\d/, /(?=.*).\d/, /(?=(?:..)*).\d/, /(?:.(?=.*\n))+/, /(.)\1*\d/, /(.)\1*?\d/, /(.)\1{5000}/, /(.)(?=\1*)\b\B/, /^(.{100}).*?\1\d/, /^(.{100}).*?(?<=\d\1)/])
        shouldPay(source, flags, flags ? pairs : letters);
    shouldPay(/(?:..){5000}\d/.source, flags, (flags ? pairs : letters).repeat(26));
}

// The code of an image does not go back into a group if what follows cannot begin as the group does.
for (const group of ["(?:aa)*", "(?:aa)+", "(aa)*", "(?:a|bc)*", "(?:bc|a)*", "(a|bc)+", "(?:bc|de|fg|hi|a)*", "(?:b*a)*", "(?:(?:bc)*a)*", "(?:a(?:aa)*;|b)*", "(?:a[ab]{0,5000})?", "(?:b|aa{0,5000})"])
    shouldPay(`.?${group}\\d`, "", letters);

// Characters of either width are given back by other code than the last one.
shouldPay(/.?[a\u{1f600}]*\d/u.source, "u", pairs.slice(0, 160));

// A lazy run looks ahead for what follows it, when it begins and when it goes on.
shouldPay(/.?.*?[\n-]-/.source, "", letters);
shouldPay(/.?b.*?c\b/.source, "", "bc".repeat(20) + letters.repeat(5) + "\nc");

// Each attempt goes to the end of its line.
if (!polls(/.*a.*$/, letters + "\n"))
    throw new Error("the enclosure did not poll");

// Short runs and counts add up.
shouldPay(/(?=(.{1,300})*\n)/.source, "", letters.repeat(10));
shouldPay(`(?:${Array.from({ length: 200 }, (_, i) => `.{${100 + i}}\\d`).join("|")})\\s*;`, "", letters);

// Exponential in the length of the pattern.
for (const choice of ["a?", "a??", "[ab]?", "(a)?", "(a)??", "(?:a|.a)", "(?:a|)", "a{0,2}", "a{1,2}?", "(?:a(?=a)|a)", "\\1?"]) {
    const row = choice.repeat(14), prefix = choice.includes("\\1") ? "(a)" : "";
    for (const source of [`${row}\\b\\B`, `(?=${row}\\b\\B)`, `(?:${row}\\b\\B)?`])
        shouldPay(`^${prefix}(?:${source})`, "", letters.slice(0, 30));
}
// The JIT compares the "a" in front of the class.
shouldPay("b?a?[bb]a".repeat(16) + ";", "", "ba".repeat(40));
shouldPay(";[Bab]*[BC](?i:aba)[aAb]*".repeat(20) + "\\d", "", ";BaBaba".repeat(12) + "-".repeat(100));

// These begin with ^, or have a character in front of the run, and still read the subject many times.
for (const { source } of [/^a*a*\d/, /^a*b?a*\d/, /^a*(?:b|)a*\d/, /^a*aa*\d/, /^(?:a*a){2}\d/, /^a*(?=a*\d)/, /^a*(?<=\d[ab]*)/, /^(a*)\1\d/, /^(?<n>a*)\k<n>\d/, /(?:^|a)a*\d/, /.b?a*\d/, /(?:b|a)a+\d/, /.?\Ba*\d/])
    shouldPay(source, "", letters);
shouldPay(/^.?\s*\d/.source, "m", "\n".repeat(400) + "--");
shouldPay(/.?Aa*\d/.source, "i", letters);
shouldPay(/\b[a ]*\d/.source, "", "a ".repeat(400));
shouldPay(/\u0100[^\xff\n]*\d/.source, "", "\u0100".repeat(400));
for (const { source } of [/^a*(?:aa)*\d/, /^(?:a(?=a*\n))*\d/, /^a*(?=(?:aa)*)a\d/])
    shouldPay(source, "", letters);

// With one alternative a search can skip the starts inside a run, which does nothing for the runs behind that.
for (const regExp of [/a*[ab]*[ac]*\d/, /\s*a[ab]*a[ab]*[ac]*\d/, /\s*a[ab]*?(?=a*\d)/]) {
    if (!polls(regExp, letters + "\n0"))
        throw new Error(regExp + " did not poll");
}
