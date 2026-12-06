//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10", "--useZombieMode=1")
//@ runDefault
//@ runDefault("--usePollingTraps=1")
// Only in these modes: others compile again on purpose.
// Where an exit in a loop cannot lead back to the code that there is, the code that follows knows of it.

const turns = testLoopCount * 5;
const nothing = () => { };
noInline(nothing);

function loop(body) {
    const run = Function("x", "list", "n", "call", `
        let total = x, isBack;
        const result = { value: 0 };
        for (let i = 0; i < n; ++i) {
            isBack = $vm.ftlTrue();
            ${body}
            total = total.add(x);
        }
        return [isBack, total, result];`);
    noInline(run);
    return (list, limit, call = nothing) => {
        const [isBack, total] = run(new Decimal(1), list, turns * 2, call);
        if (total.toString() != turns * 2 + 1)
            throw new Error(`${body}: ${total}`);
        if ($vm.useFTLJIT() && (!isBack || reoptimizationRetryCount(run) > limit))
            throw new Error(`${body}: ${isBack}, optimized again ${reoptimizationRetryCount(run)} times`);
    };
}

// The code that is made next takes the place of older garbage, and has the rest overwritten.
function collect(shouldCollect) {
    if (shouldCollect) {
        fullGC();
        Function("")();
    }
}
noInline(collect);
noDFG(collect);
const clearStack = depth => depth ? clearStack(depth - 1) + 1 : 0;
const makeGarbage = () => [1, 2, 3, 4].forEach(i => Function(`// ${i}`)());

// Whichever code runs keeps the way back. Then none does, and it goes.
{
    makeGarbage();
    const run = loop("result.value = list[+(i == turns)] % 2; call(i == turns - 1 | i == turns + 1);");
    run([2, -2], 0, collect);
    run([2, -2], 0, collect);
    makeGarbage();
    clearStack(100);
    collect(true);
    run([2, -2], 1, collect);
}

// Code that is entered in a loop keeps the DFG code without the replacement.
{
    const list = [{ value: 1 }, { second: 1, value: 1 }, false];
    const replace = i => {
        if (i != turns - 1)
            return;
        list[2] = true;
        for (let j = 0; j < 200; ++j)
            run(list, Infinity, replace);
        list[2] = false;
        clearStack(100);
        collect(true);
    };
    noInline(replace);
    noDFG(replace);
    makeGarbage();
    const run = loop("if (list[2]) return [true, n + list.length - 2]; result.value = list[+(i == turns)].value; call(i);");
    run(list, 2, replace);
}

// One watchpoint takes all. What was only kept does not count.
{
    const prototype = { value: 1 };
    const change = i => {
        if (i == turns)
            prototype.value = 2;
    };
    noInline(change);
    noDFG(change);
    loop("call(i); result.value = list[0].value;")([Object.create(prototype)], 2, change);
}

// Without an entry, a replacement that has something to learn goes at once.
{
    function run(x, list, n, when) {
        let total = x;
        const result = { value: 0, isInFTL: true };
        for (let i = 0; i < n; ++i) {
            result.value = list[+(i == when)] % 2;
            total = total.add(x);
            result.isInFTL &&= $vm.ftlTrue();
        }
        return result.isInFTL && !total.isNaN();
    }
    noInline(run);
    const x = new Decimal(1);
    for (let i = 0; i < turns && !run(x, [2, -2], 9, -1); ++i) { }
    run(x, [2, -2], turns, 5);
    if ($vm.useFTLJIT() && (!run(x, [2, -2], 9, 5) || reoptimizationRetryCount(run) != 1))
        throw new Error(`no entry: optimized again ${reoptimizationRetryCount(run)} times`);
}

// DFG code without a replacement counts, so the next wait is longer.
loadString(`{
    const x = new Decimal(1), list = [2, -2], turnsInBaseline = [0, 0, 0], result = { value: 0 };
    let total = x;
    for (let i = 0; i < turns * 3; ++i) {
        result.value = list[+(i > turns)] % 2;
        result.value = list[+(i > turns * 2)] % 2;
        total = total.add(x);
        turnsInBaseline[i / turns | 0] += !$vm.dfgTrue();
    }
    if ($vm.useFTLJIT() && turnsInBaseline[2] < turnsInBaseline[1] * 2)
        throw new Error(\`global code: \${turnsInBaseline} turns in Baseline code\`);
}`);

// Too many exits are not let off.
{
    function run(x, list, n) {
        let total = x;
        for (let i = 0; i < n; ++i)
            total = total.add(x);
        return list[0].value + total.isNaN();
    }
    noInline(run);
    const x = new Decimal(1);
    for (let i = 0; i < 10; ++i)
        run(x, [{ value: 1 }], 1);
    run(x, [{ value: 1 }], turns);
    for (const key of ["second", "third"]) {
        const list = [{ [key]: 1, value: 1 }];
        for (let i = 0; i < 1000; ++i)
            run(x, list, 1);
    }
    if ($vm.useFTLJIT() && reoptimizationRetryCount(run) != 1)
        throw new Error(`optimized again ${reoptimizationRetryCount(run)} times`);
}
