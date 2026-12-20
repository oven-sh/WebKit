//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A search of the same subject may begin with the table of failed searches. That has rows for the runs of a lookbehind too.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

for (const letters of [300, 9000]) {
    for (const inFront of ["", "中 "]) {
        const run = inFront + "1234567891".repeat(letters / 10);
        for (let i = 0; i < 6; ++i) {
            shouldBe(/(?<=(?:x|yy)\d*)[0-9]|%%/.exec(run + "%%")?.index ?? null, run.length, `nothing in front of the run, ${letters} letters, search ${i}`);
            shouldBe(/(?<=(?:x|yy)\d*)[0-9]|%%/.exec(run + "x12%%")?.index ?? null, run.length + 1, `x behind the run, ${letters} letters, search ${i}`);
            shouldBe(/(?<=(x|yy)\d*)[a-c]|%%/.exec("yy" + run + "c%%")?.index ?? null, inFront ? run.length + 3 : run.length + 2, `${letters} letters, search ${i}`);
        }
    }
}
