//@ runDefault("--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=100", "--thresholdForOptimizeAfterWarmUp=100")
//@ run("no-regexp-jit", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=100", "--thresholdForOptimizeAfterWarmUp=100", "--useRegExpJIT=0")

// The DFG folds a match of a constant however long that backtracks, and does not hang in it.

load("./resources/regexp-time-limit.js", "caller relative");

function check(expression, expected, shouldFold = true) {
    const run = new Function(`return ${expression};`);
    noInline(run);
    const polls = () => {
        const before = $vm.regExpLinearEngineCounts().overBudget;
        if (String(run()) !== expected)
            throw new Error(`${expression} is wrong`);
        return $vm.regExpLinearEngineCounts().overBudget > before;
    };

    if (!polls())
        throw new Error(`${expression} did not poll`);
    while (!numberOfDFGCompiles(run))
        polls();
    polls();
    if (polls() && shouldFold && $vm.useDFGJIT())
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

// Only the main thread can make this search in linear time.
check("many.replace(/(?:a+)+b|a/g, 'cc').length", "20000", false);

shouldNotHaveTakenMinutes();
