//@ skip if $memoryLimited
//@ slow!
//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A long search is given up where it can't be expected to be through in time at the pace that it has had. In each of these subjects there is a stretch where every attempt takes many steps, and a long rest in
// which none does. The search goes on in front of that stretch, as no match can begin further in front. What it has passed there belongs to its pace.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

{
    const letters = 20000;
    const subject = "ab".repeat(letters / 2) + "c".repeat(80000);
    const regExp = /(?:(?:a|b){1,60}?z?){1,90}#|c/;
    shouldBe(regExp.exec(subject)?.index, letters, "a character behind a long run");
    shouldBe(regExp.exec(subject)?.index, letters, "the same search again");
}

{
    const line = "some short line of text\n";
    const lines = line.repeat(40000);
    const regExp = /(?:ab?){1,10000}$/m;
    for (const pairs of [10001, 13000])
        shouldBe(regExp.exec(lines + "ab".repeat(pairs))?.index, lines.length + (pairs - 10000) * 2, `the last of ${pairs} pairs in the last line`);
}
