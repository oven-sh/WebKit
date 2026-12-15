//@ requireOptions("--regExpLinearEngineTimeShare=0.5")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Each match takes linear time, but reads the long rest of the subject.

load("./resources/regexp-time-limit.js", "caller relative");

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

const runsOnBytecode = !jscOptions().useRegExpJIT && !jscOptions().useRegExpImageMode;
const count = runsOnBytecode ? 50000 : 400000;
const subject = ";".repeat(count) + " ".repeat(100000);
shouldBe(subject.split(/;(?![^(]*\))/).length, count + 1, "split");
shouldNotHaveTakenMinutes();
