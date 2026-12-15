//@ requireOptions("--regExpBacktrackingAllowance=16", "--maxRegExpStackSize=524288")
//@ runDefault
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Each match reads far, so the table has to go first after a few. If less is reported than was wasted, that takes hundreds.

function check(regExp, prefix = "") {
    for (const length of [24000, 32000, 48000]) {
        const before = $vm.regExpLinearEngineCounts().overBudget;
        const rest = (prefix + "a".repeat(length)).replace(regExp, "");
        const overBudget = $vm.regExpLinearEngineCounts().overBudget - before;
        if (rest !== prefix || overBudget > 50)
            throw new Error(`${regExp} left ${rest.length - prefix.length} of ${length} characters, with ${overBudget} matches over budget`);
    }
}

const { useJIT, useRegExpJIT, useRegExpImageMode } = jscOptions();

// Machine code and flat programs run out of stack. The bytecode behind them pays for each alternative, and is over budget at once.
if (useJIT)
    check(/((b)|c|d|e|f|g|(a))*x|a/g);

// The JIT also leaves a match to the bytecode at an empty iteration.
if (useRegExpJIT && !useRegExpImageMode) {
    check(/(?=.*?(?:b|c|d|e|f|g|h|i|j|k|l|$)(?:x?){2})!|a/g);
    check(/(?=a)(?<=(?:x?){2}(?:b|c|d|e|f|g|h|i|j|k|l|^).*?)!|a/g, "-".repeat(24000));
}

// The bytecode takes no step on its way to the end and back.
check(/(?:x?){2}a(?=.*(?<=.*))/g);

// Nor on its way to the end of the line. To read that once is within budget.
if (!useRegExpImageMode) {
    const before = $vm.regExpLinearEngineCounts().overBudget;
    if (/.*a(?:x?){2}!.*$/.test("a!" + "-".repeat(1000) + "\n") || $vm.regExpLinearEngineCounts().overBudget !== before)
        throw new Error("matched a line that is not the last, or was over budget");
}
