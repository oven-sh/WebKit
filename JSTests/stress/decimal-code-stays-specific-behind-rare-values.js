//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100")
//@ runDefault
// Only in this mode: others compile again on purpose.
// What an inline cache learns does not make an access or a call generic, whichever code has exited for it.

if (!$vm.useFTLJIT())
    quit();

const x = new Decimal(1), turns = testLoopCount * 5;
const shapes = () => [{ value: 1 }, { second: 1, value: 1 }, { third: 1, value: 1 }];
const read = o => o.value;
noDFG(read);
const iterator = { result: null, next() { return this.result; }, [Symbol.iterator]() { return this; } };
noInline(iterator.next);
function iterable(result) {
    iterator.result = result;
    return iterator;
}

// A third shape comes in the last turn. Generic code would stay where it is.
function notices(name, body, calls, n) {
    const run = Function("total", "x", "list", "read", "n", "last", `
        let count = 0, isOptimized = 0, wasBack, isBack;
        for (let i = 0; i < n; ++i) {
            wasBack = isBack;
            isOptimized |= $vm.dfgTrue();
            const third = 2 * (i == last);
            ${body}
            isBack = $vm.ftlTrue();
            total = total.add(x);
        }
        return [wasBack && !isBack, total, count];`);
    noInline(run);
    const list = shapes();
    for (let i = 1; i < calls; ++i)
        run(x, x, list, read, n, -1);
    const [hasNoticed] = run(x, x, list, read, n, n - 1);
    if (!hasNoticed || !reoptimizationRetryCount(run))
        throw new Error(`${name}: ${hasNoticed}, optimized again ${reoptimizationRetryCount(run)} times`);
}
notices("replacement", "count += list[third | i == n - 500].value;", 8, turns);
notices("DFG", "count += list[third | isOptimized & (i & 127) == 100].value;", 1, turns);
notices("two copies", "count += read(list[third | i > n / 4 & (i & 2047) == 500]) + read(list[i > n / 4 & (i & 2047) == 1500]);", 1, turns * 2);
notices("instanceof", "count += list[third | i > n / 4 & (i & 511) == 500] instanceof Array;", 1, turns);
notices("result of an iterator", "const [value] = iterable(list[third | i > n / 4 & (i & 511) == 500]); count += value;", 1, turns);

// It has nothing to learn of the arguments of a call.
{
    function run(total, x, list, n) {
        let text;
        for (let i = 0; i < n; ++i) {
            text = "ab".charAt(list[i & 1]);
            total = total.add(x);
        }
        return [total, text];
    }
    noInline(run);
    run(x, x, [1, 1.5], turns);
    if (reoptimizationRetryCount(run) != 1)
        throw new Error(`arguments: optimized again ${reoptimizationRetryCount(run)} times`);
}

// The result tells whether the call is inlined.
for (const [call, isRare, usual, rare] of [
    ["list[isRare]()", "i > n / 8 & (i & 8191) == 8000", () => $vm.ftlTrue(), () => false],
    ["inlined(...list[isRare])", "+(i > n / 8)", [1], Array(20).fill(1)],
]) {
    const inlined = () => $vm.ftlTrue();
    noDFG(inlined);
    if (typeof usual == "function")
        noDFG(usual);
    const run = Function("total", "x", "list", "inlined", "n", `
        let isInlined;
        for (let i = 0; i < n; ++i) {
            const isRare = ${isRare};
            isInlined = ${call};
            total = total.add(x);
        }
        return [isInlined, total];`);
    noInline(run);
    const [isInlined] = run(x, x, [usual, rare], inlined, 8192 * 9);
    if (!isInlined || reoptimizationRetryCount(run) != 1)
        throw new Error(`${call}: ${isInlined}, optimized again ${reoptimizationRetryCount(run)} times`);
}
