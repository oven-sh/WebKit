//@ requireOptions("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1", "--useRegExpLastTurn=0", "--regExpHeadStart=0")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Wherever a match spends its time, it is noticed. If it takes more than linear time, it is stopped too.
// The share of the time is that of an idle machine. On a busy one the subjects would have to be 200 times as long.

load("./resources/regexp-linear-counts.js", "caller relative");
load("./resources/regexp-time-limit.js", "caller relative");

// Another alternative and the end of the subject keep the search from skipping starts.
function check(source, flags, subjectOf, expectation = shouldBeAnswered) {
    const regExp = new RegExp(`${source}|!`, flags);
    expectation(regExp, scale => regExp.exec(`${subjectOf(20000 * scale)}\n0-;`));
}

const letters = n => "a".repeat(n);
const pairs = n => "\u{1f600}".repeat(n);

// The engines have code of their own for each kind of atom, quantifier and direction.
for (const [atom, flags] of [["a", ""], ["a", "i"], ["[ab]", ""], ["\u{1f600}", "u"], ["[\u{1f600}\u{1f601}]", "u"], ["[\u{1f600}\u{20000}]", "u"], ["[a\u{1f600}]", "u"]]) {
    for (const quantifier of ["*", "*?", "{0,100}", "{0,100}?", "{100}"]) {
        const run = atom + quantifier;
        for (const source of [`.?${run}\\d`, `(?<=${run}\\d${run})`])
            check(source, flags, flags === "u" ? pairs : letters, quantifier[0] === "*" ? shouldBeAnswered : shouldBeRaced);
    }
}

for (const flags of ["", "u"]) {
    for (const { source } of [/.(?:..)*\d/, /.(?:..)*?\d/, /(?=.*).\d/, /(?=(?:..)*).\d/, /(?:.(?=.*\n))+/, /(.)\1*\d/])
        check(source, flags, flags ? pairs : letters);
    for (const { source } of [/(?:..){100}\d/, /^(.{100}).*?\1\d/, /^(.{100}).*?(?<=\d\1)/])
        check(source, flags, flags ? pairs : letters, shouldBeRaced);
}

// A lazy run looks ahead for what follows it, when it begins and when it goes on.
check(/.?.*?[\n-]-/.source, "", letters);
check(/.?b.*?c\b/.source, "", n => "bc".repeat(n / 20) + letters(n) + "\nc");

// Alternatives that fail at once, with and without a first character to dispatch on, and ones that fail late.
const alternatives = alternativeOf => `(?:${Array.from({ length: 200 }, (_, i) => alternativeOf(i)).join("|")})\\s*;`;
for (const first of ["[ab]", "."])
    check(alternatives(i => `${first}\\b.{${i % 10}}`), "", letters);
check(alternatives(i => `[a${String.fromCharCode(0x100 + i)}]{40}\\d`), "", letters);

for (const { source, flags } of [/\w{1000}\d\s*;/, /a{1000}\d\s*;/, /(?:\wa){500}\d/, /\u{1f600}{1000}\d\s*;/u, /[\u{1f600}\u{1f601}]{1000}\d\s*;/u, /[\u{1f600}\u{20000}]{1000}\d\s*;/u])
    check(source, flags, flags ? pairs : letters);

// These are slow although they begin with ^.
for (const { source } of [/^a*a*\d/, /^(?:a*a){2}\d/, /^a*(?=a*\d)/, /^(a*)\1\d/, /^(?<n>a*)\k<n>\d/, /^\w*(?i:a)\w*;/])
    check(source, "", letters);
check(/^.?\s*\d/.source, "m", n => "\n".repeat(n) + "--");

// Each text takes a pass over the subject before anything that is remembered is of use. That is no reason to give up if they are few.
function shouldNotBeLeftToBacktracking(regExp, tags) {
    shouldBeAnswered(regExp, scale => {
        if (regExp.test(tags.repeat(10000 * scale / tags.length) + "</x>"))
            throw new Error(`${regExp} matched`);
    });
}
shouldNotBeLeftToBacktracking(/<(t[dh])>.*?<\/\1>/i, "<td><th>");
shouldNotBeLeftToBacktracking(/<(?=(h[1-6])>)(.*?)<\/\1>/i, "<h1><h2><h3><h4>");
shouldNotBeLeftToBacktracking(/<([1-4]{2}|hr)>.*?<\/\1>/i, "<11><12><13><14><21><22><23><24><31><32><hr>");
// A flat program has loops of its own for a run in front of a backreference.
shouldNotBeLeftToBacktracking(/(["']).*?=\1/, '"x=x');
shouldNotBeLeftToBacktracking(/(["']).*=\1/, '"x=x');
// The ways to spell a word are one text, unless some reference can tell them apart.
const spellings = Array.from({ length: 128 }, (_, bits) => "heading".replace(/./g, (letter, i) => bits >> i & 1 ? letter.toUpperCase() : letter));
shouldNotBeLeftToBacktracking(/<(heading\d)>.*?<\/\1>/i, spellings.map((word, i) => `<${word}${i % 3}>`).join(""));

shouldNotHaveTakenMinutes();
