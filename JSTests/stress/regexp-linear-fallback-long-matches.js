//@ requireOptions("--useRegExpSpareProcessor=0", "--regExpHeadStart=0")
//@ runDefault
//@ run("image", "--useRegExpImageMode=1")

// Each match takes backtracking exponential time, and the racer a few intervals to earn. What a list of them saves has to pay for a longer one.

load("./resources/regexp-time-limit.js", "caller relative");

const count = 1000;
const regExp = new RegExp(`${"a?".repeat(40)}${"a".repeat(40)}(?:(-)|(=))*!`, "g");
const subject = `${"a".repeat(40)}${"-=".repeat(10000)}!`.repeat(count);
for (let i = 1; i <= count; ++i) {
    if (regExp.exec(subject)?.[2] !== "=" || regExp.lastIndex !== subject.length / count * i)
        throw new Error(`match ${i} ends at ${regExp.lastIndex}`);
}

shouldNotHaveTakenMinutes();
