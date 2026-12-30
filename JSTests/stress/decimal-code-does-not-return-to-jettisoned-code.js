//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--usePollingTraps=1")
//@ runDefault
// Only in this mode: others compile at other times.
// Only the DFG code takes the value for a constant: a proxy passes before the FTL compiles.

const prototype = { value: 1 };
const list = [Object.create(prototype), new Proxy(prototype, { })];

function run(x, n, when) {
    let total = x, wrong = 0, isOptimized = 0, others = 0;
    for (let j = 0; j < n; j += 50) {
        for (let i = j; i < j + 50; ++i) {
            isOptimized |= $vm.dfgTrue();
            const isOther = isOptimized & others < 300;
            others += isOther;
            wrong += list[isOther].value != 1 + (i > when);
            if (i == when)
                prototype.value = 2;
            total = total.add(x);
        }
    }
    return [wrong, total];
}
noInline(run);

const [wrong] = run(new Decimal(1), testLoopCount * 20, testLoopCount * 10 + 5);
if (wrong)
    throw new Error(`${wrong} wrong values`);
