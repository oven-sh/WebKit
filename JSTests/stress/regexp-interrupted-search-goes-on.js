//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A search of many million turns stops now and then for the traps of the VM, and goes on where its last attempt began.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const run = "a".repeat(20000);
const pair = "\u{1f600}";
for (const [regExp, subject, found] of [
    [/(?:ab?){0,1000}e/, run + "c" + run + "e", 1001],
    [/(?:ab?){0,1000}e/, pair + run + "e", 1001],
    [/(?:ab?){0,1000}e/u, pair + run + pair + run + "e", 1001],
    [/(?:ab?|\u{1f600}){0,1000}e/u, (run + pair).repeat(2) + "e", 1002],
    [/(?:ab?){0,1000}f|(?:ab?){0,900}e/, run + "e", 901],
    [/(?<=a)(?:ab?){0,1000}e/, run + "e", 1001],
    [/^(?:ab?){0,1000}e/m, run + "\n" + run + "\naae", 3],
    [/((?:(a)b?){0,1000})(e)/, run + "e", 1001],
]) {
    const match = regExp.exec(subject);
    shouldBe(match?.index, subject.length - found, `index of ${regExp}`);
    shouldBe(match[0].length, found, `length of ${regExp}`);
    if (match.length > 1) {
        shouldBe(match[1].length, 1000, `first group of ${regExp}`);
        shouldBe(match[2] + match[3], "ae", `other groups of ${regExp}`);
    }
    shouldBe(subject.search(regExp), subject.length - found, `search() of ${regExp}`);
    shouldBe(regExp.test(subject.slice(0, -1) + "g"), false, `test() of ${regExp} without a match`);
}
