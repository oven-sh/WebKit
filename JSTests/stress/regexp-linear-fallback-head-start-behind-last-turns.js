//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")

// A flat program gives each of these up within a millisecond, with the right answer. No race is worth winning, and no list has them.

load("./resources/regexp-linear-counts.js", "caller relative");

const rules = Array.from("bcdefg", letter => new RegExp(`(a+)+${letter}`, "y"));
const letters = "a".repeat(200);
shouldCountAtSomeScale("answeredInHeadStart", "a rule", scale => {
    for (let i = 0; i < 20 * scale; ++i) {
        for (const rule of rules) {
            rule.lastIndex = i % 100;
            if (rule.test(letters))
                throw new Error(`${rule} matched`);
        }
    }
});
