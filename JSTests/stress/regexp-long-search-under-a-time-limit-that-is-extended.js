//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A time limit is checked every few milliseconds, and each time lets the program go on. A search that takes longer than that still gets to its end.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

$vm.checkTimeLimitAndGoOn(5);

const run = "a".repeat(100000);
for (const [regExp, subject, index] of [
    [/(?:ab?){0,1000}[ef]/, run + "e", run.length - 1000],
    [/(?:(?<n>a)b?|(?<n>c)){0,200}[ef]/, run + "e", run.length - 200],
])
    shouldBe(regExp.exec(subject)?.index, index, `${regExp}`);

// One attempt takes most of the time.
shouldBe(/^(?:ab?|b)*(?:ab?|c){0,3000}[ef]/.test("a".repeat(6000) + "g"), false, "a search of one attempt");
