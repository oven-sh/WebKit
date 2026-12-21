//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")

// A flat program reaches Yarr::matchLimit in each of these within a millisecond. No race is worth winning, and no list has them.

load("./resources/regexp-linear-counts.js", "caller relative");

function check(what, source, letters, starts) {
    const rules = Array.from("bcdefg", letter => new RegExp(source + letter, "y"));
    shouldCountAtSomeScale("answeredInHeadStart", what, scale => {
        for (let i = 0; i < 20 * scale; ++i) {
            for (const rule of rules) {
                rule.lastIndex = i % starts;
                if (rule.test(letters))
                    throw new Error(`${rule} matched`);
            }
        }
    });
}

check("a rule that is given up with the right answer", "(a+)+\\1", "a".repeat(70), 10);
check("a rule that the table of failed searches answers", "(a+)+", "a".repeat(200), 100);
