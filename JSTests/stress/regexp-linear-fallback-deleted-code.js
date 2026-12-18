//@ requireOptions("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1", "--releaseIdleRegExpCodeWhenShrinkingFootprint=1", "--useConcurrentJIT=0", "--destroy-vm")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// The VM drops code in the middle of a search whose matches are known, and the search goes on. The last list is left for the VM's destructor.

load("./resources/regexp-linear-counts.js", "caller relative");

const regExp = /a*b|(a)/g;
const subject = "a".repeat(1000000);

function nextMatchesAreKnown() {
    const { raced, answeredByLinearEngine } = countsOf(() => {
        for (let i = 0; i < 50; ++i) {
            const start = regExp.lastIndex;
            if (!(i & 1 ? regExp.test(subject) : regExp.exec(subject)?.[1] === "a") || regExp.lastIndex !== start + 1)
                throw new Error(`the match from ${start} ends at ${regExp.lastIndex}`);
        }
    });
    return !raced && answeredByLinearEngine === 50;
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
    while (!nextMatchesAreKnown()) { }
    if (step < waysToDropCode.length) {
        waysToDropCode[step]();
        setTimeout(() => goOn(step + 1), 0);
    }
})(0);
