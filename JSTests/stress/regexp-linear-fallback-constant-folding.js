//@ runDefault("--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=100", "--thresholdForOptimizeAfterWarmUp=100")
//@ run("concurrent", "--thresholdForJITAfterWarmUp=100", "--thresholdForOptimizeAfterWarmUp=100")
//@ run("full-share", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=100", "--thresholdForOptimizeAfterWarmUp=100", "--regExpLinearEngineTimeShare=1")
//@ run("concurrent-full-share", "--thresholdForJITAfterWarmUp=100", "--thresholdForOptimizeAfterWarmUp=100", "--regExpLinearEngineTimeShare=1")
//@ run("no-regexp-jit", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=100", "--thresholdForOptimizeAfterWarmUp=100", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")

// The DFG folds a match of a constant that a race has ended, and does not hang in it. It folds none that gets to the limit of the JIT or to a flat program.

load("./resources/regexp-linear-counts.js", "caller relative");
load("./resources/regexp-time-limit.js", "caller relative");

function check(expression, expected, { mayReachLimit } = {}) {
    const run = new Function(`return ${expression};`);
    noInline(run);
    const isAnswered = () => countsOf(() => {
        if (String(run()) !== expected)
            throw new Error(`${expression} is wrong`);
    }).answeredByLinearEngine;
    while (!numberOfDFGCompiles(run))
        isAnswered();
    isAnswered();
    if (isAnswered() && !mayReachLimit && $vm.useDFGJIT())
        throw new Error(`${expression} was not folded`);
}

const few = "a".repeat(60) + "!";
check("/(?:a+)+b|!/.test(few)", "true");
check("/(?:a+)+\\d/.test(few)", "false");
check("/(a+)+b|(!)/.exec(few)", "!,,!");
check("/(a+)+\\1b|(!)/.exec(few)", "!,,!");
check("few.search(/(a|a)*b|!/)", "60");
check("few.replace(/(a+)+b|(!)/, '$2$2').length", "62");

// The longest constant that the DFG looks at.
const many = "a".repeat(10000);
check("many.replace(/.*b|a{500}/g, 'c').length", "20");
// In a slow build, the default share is not always enough for this one.
check("many.replace(/(?:a+)+b|a/g, 'cc').length", "20000", { mayReachLimit: jscOptions().useRegExpJIT && jscOptions().regExpLinearEngineTimeShare < 1 });

shouldNotHaveTakenMinutes();
