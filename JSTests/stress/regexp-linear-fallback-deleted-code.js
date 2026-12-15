//@ requireOptions("--releaseIdleRegExpCodeWhenShrinkingFootprint=1", "--useConcurrentJIT=0", "--destroy-vm")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// A search whose matches begin on its table loses it when the VM drops code, and goes on. The last table is left for the VM's destructor.

const regExp = /a*b|(a)/g;
const subject = "a".repeat(2000);

function nextMatchesGoOverBudget() {
    const before = $vm.regExpLinearEngineCounts().overBudget;
    for (let i = 0; i < 50; ++i) {
        const start = regExp.lastIndex;
        if (!(i & 1 ? regExp.test(subject) : regExp.exec(subject)?.[1] === "a") || regExp.lastIndex !== start + 1)
            throw new Error(`the match from ${start} ends at ${regExp.lastIndex}`);
    }
    return $vm.regExpLinearEngineCounts().overBudget > before;
}

const keepCodeThatNeedsParsing = true;
const keepCodeInUse = true;
const waysToDropCode = [
    () => $vm.deleteAllCodeWhenIdle(),
    () => $vm.shrinkFootprintWhenIdle(keepCodeThatNeedsParsing, keepCodeInUse),
    () => {
        fullGC();
        $vm.shrinkFootprintWhenIdle(keepCodeThatNeedsParsing, keepCodeInUse);
    },
];
(function goOn(step) {
    if (!nextMatchesGoOverBudget())
        throw new Error(`step ${step}: the table was kept`);
    if (nextMatchesGoOverBudget())
        throw new Error(`step ${step}: the matches do not begin on a table`);
    if (step < waysToDropCode.length) {
        waysToDropCode[step]();
        setTimeout(() => goOn(step + 1), 0);
    }
})(0);
