//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("no-spare-processor", "--useRegExpSpareProcessor=0")

// Each match takes backtracking exponential time, and no list has it. With a race for each, they would take minutes.

load("./resources/regexp-linear-counts.js", "caller relative");
load("./resources/regexp-time-limit.js", "caller relative");

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

const length = $vm.assertEnabled() ? 4000 : 40000;
const letters = "a".repeat(length);

// A lexer that looks before it reads.
const token = /(a+)+b|(a)/y;
for (let start = 0; start < length; ++start) {
    token.lastIndex = start;
    shouldBe(token.test(letters), true);
    token.lastIndex = start;
    shouldBe(token.exec(letters).join(), "a,,a");
}

// Matches that overlap.
const triple = /(a+)+b|aaa/g;
for (let start = 0; start < length - 2; ++start) {
    triple.lastIndex = start;
    shouldBe(triple.exec(letters).index, start);
}

// Short searches.
for (let i = 0; i < length / 200; ++i)
    shouldBe(`${letters.slice(0, 200)}${i}`.replace(/(a+)+b|a/g, ""), String(i));

// Many patterns in turn.
const rules = Array.from({ length: 20 }, (_, i) => new RegExp(`(a+)+${i}`, "y"));
for (let start = 0; start < length / rules.length; ++start) {
    for (const rule of rules) {
        rule.lastIndex = start;
        shouldBe(rule.test(letters), false);
    }
}

// Subjects of one length that come to the same addresses.
const field = /(?:a+)+b|a(?=.*?(\d))/;
for (let i = 0; i < length; ++i) {
    const end = i % 3 ? String(i % 7).padStart(1 + i % 5, "-") : "";
    shouldBe(field.exec(letters.slice(0, 50) + end.padEnd(6, "-"))?.[1], end.at(-1));
    if (!(i % 500))
        edenGC();
}

// Harmless matches are soon left to backtracking again.
sleepSeconds(0.002);
shouldBe(countsOf(() => field.exec("a1")).answeredInHeadStart, 0);

shouldNotHaveTakenMinutes();
