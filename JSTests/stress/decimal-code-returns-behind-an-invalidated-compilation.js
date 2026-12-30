//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=1", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100")
//@ runDefault
// Only in this mode: a compilation has to be ready before it is invalidated.

// Only the FTL inlines the function, and watches the variables.
function reader(name) {
    const variables = Array.from({ length: 7 }, (_, i) => name + i);
    loadString(`var ${variables.map(variable => `${variable} = 1`)};`);
    const read = Function(`return ${variables.join("+")};`);
    noDFG(read);
    read();
    return [read, variables];
}

// A compilation begins in one of these stretches, and has no time to end in it. To ask for code is to wait for all that are under way.
let variables = [], turnsInDFG = 0;
function step(isOptimized, isInFTL) {
    if (isInFTL)
        return;
    turnsInDFG += isOptimized;
    if (isOptimized && variables.length) {
        if (turnsInDFG % 1000)
            return;
        sleepSeconds(0.005);
        globalThis[variables.pop()] = 2;
    }
    if (!isOptimized || !(turnsInDFG % 100))
        $vm.codeBlockFor(step);
}
noInline(step);
noDFG(step);

function run(x, read, outer, inner, rare) {
    let total = x;
    const result = { value: 0, isInFTL: false };
    for (let i = 0; i < outer; ++i) {
        for (let j = 0; j < inner; ++j) {
            if (j < rare)
                result.value = read();
            total = total.add(x);
            result.isInFTL = $vm.ftlTrue();
            step($vm.dfgTrue(), result.isInFTL);
        }
    }
    return result.isInFTL && !total.isNaN();
}
noInline(run);

function single(x, read, n) {
    let total = x;
    const result = { value: 0, isInFTL: false };
    for (let i = 0; i < n; ++i) {
        result.value = read();
        total = total.add(x);
        result.isInFTL = $vm.ftlTrue();
        step($vm.dfgTrue(), result.isInFTL);
    }
    return result.isInFTL && !total.isNaN();
}
noInline(single);

if ($vm.useFTLJIT()) {
    const x = new Decimal(1);
    let read;
    [read, variables] = reader("a");
    if (!single(x, read, testLoopCount * 5))
        throw new Error("the first entry");

    // The entry is in the outer loop. Only the one that takes its place has the branch.
    variables = [];
    run(x, null, 2, 9, 0);
    run(x, null, testLoopCount, 9, 0);
    [read, variables] = reader("b");
    if (!run(x, read, 1, testLoopCount * 5, 5))
        throw new Error("an entry that moves");
}
