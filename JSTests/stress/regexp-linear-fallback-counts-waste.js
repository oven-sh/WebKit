//@ requireOptions("--useRegExpLinearEngineClock=0", "--regExpStepsPerSliceForTesting=64", "--regExpLinearEngineTimeShare=0.125")
//@ requireOptions("--maxRegExpStackSize=524288")
//@ runDefault
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Each match reads far, so the table has to go first after a few. If less is counted than was read, that takes hundreds.

function check(regExp, prefix = "") {
    for (const length of [24000, 32000, 48000]) {
        const before = $vm.regExpLinearEngineCounts().overBudget;
        const rest = (prefix + "a".repeat(length)).replace(regExp, "");
        const overBudget = $vm.regExpLinearEngineCounts().overBudget - before;
        if (rest !== prefix || overBudget > 50)
            throw new Error(`${regExp} left ${rest.length - prefix.length} of ${length} characters, and ${overBudget} matches polled`);
    }
}

const { useJIT, useRegExpJIT, useRegExpImageMode } = jscOptions();

// Machine code and flat programs run out of stack.
if (useJIT)
    check(/((b)|c|d|e|f|g|(a))*x|a/g);

// The JIT also leaves a match to the bytecode at an empty iteration.
if (useRegExpJIT && !useRegExpImageMode) {
    check(/(?=.*?(?:b|c|d|e|f|g|h|i|j|k|l|$)(?:x?){2})!|a/g);
    check(/(?=a)(?<=(?:x?){2}(?:b|c|d|e|f|g|h|i|j|k|l|^).*?)!|a/g, "-".repeat(24000));
}

// The bytecode takes no step on its way to the end and back.
check(/(?:x?){2}a(?=.*(?<=.*))/g);
