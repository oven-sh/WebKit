//@ requireOptions("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1", "--maxRegExpStackSize=524288", "--regExpHeadStart=0")
//@ runDefault
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// One backtracking engine leaves each match of these searches to another.

load("./resources/regexp-linear-counts.js", "caller relative");
load("./resources/regexp-time-limit.js", "caller relative");

function check(regExp, prefix = "") {
    shouldBeAnswered(regExp, scale => {
        if ((prefix + "a".repeat(24000 * scale)).replace(regExp, "") !== prefix)
            throw new Error(`${regExp} has missed some`);
    }, scale => 20000 * scale);
}

// Machine code and flat programs run out of stack.
check(/((b)|c|d|e|f|g|(a))*x|a/g);
check(/(?!(?:a|\w-)*x)a!|(.)/g);

// The JIT also leaves a match to the bytecode at an empty iteration.
check(/(?=.*?(?:b|c|d|e|f|g|h|i|j|k|l|$)(?:x?){2})a!|a/g);
check(/(?=a)(?<=(?:x?){2}(?:b|c|d|e|f|g|h|i|j|k|l|^).*?)a!|a/g, "-".repeat(24000));
check(/(?:x?){2}a(?=.*(?<=.*))/g);

shouldNotHaveTakenMinutes();
