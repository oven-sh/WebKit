//@ requireOptions("--regExpLinearEngineTimeShare=0", "--useRegExpSpareProcessor=0", "--regExpHeadStart=0")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0") if $buildType != "debug"
//@ run("image", "--useRegExpImageMode=1") if $buildType != "debug"
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Backtracking alone ends this search at its first match, which it gives up. The others need not all wait for that, although the racer earns no time.
// The first has too many texts to refer to for a table of failed searches. In a debug build, an interpreter takes minutes to reach matchLimit once.

load("./resources/regexp-time-limit.js", "caller relative");

const count = 400;
const subject = "a".repeat(700) + `${"a".repeat(40)}${"-=".repeat(2000)}!`.repeat(count) + "b";
const matches = subject.matchAll(/(a+)+\1b|(a+)(?:(-)|(=))*!/g).toArray();
if (matches.length !== count)
    throw new Error(`${matches.length} matches`);

shouldNotHaveTakenMinutes();
