//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForOptimizeAfterLongWarmUp=200", "--thresholdForOptimizeSoon=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=200")
//@ runDefault
//@ runDefault("--useDecimalReuse=0")
// next() inlines the only generator it has seen, and hands it either its argument or undefined.

load("./resources/decimal-rounds.js", "caller relative");

const one = new Decimal(1), rounds = 3000, bytes = new Float64Array(rounds);
let turns = 1;
function* sum() {
    let total = yield;
    for (let i = 0; i < turns; ++i)
        total = total.add(one);
    return total;
}
function resume(count, start) {
    turns = count;
    const steps = sum();
    steps.next(one);
    return steps.next(start).value;
}
noDFG(resume);
function run() {
    for (let i = 0; i < rounds; ++i) {
        bytes[i] = $vm.heapTotalBytesAllocated();
        if (resume(400, one).toString() !== "401")
            throw new Error(`round ${i}`);
    }
}
noDFG(run);
run();

// One object in each turn takes 32 bytes.
const perTurn = (bytes.at(-1) - bytes.at(-501)) / (500 * 400);
if ($vm.useDFGJIT() && $vm.useFTLJIT() && perTurn >= 16)
    throw new Error(`${perTurn} bytes a turn`);

// Something else resumes it.
const other = { add: value => value };
for (let i = 0; i < rounds; ++i) {
    if (resume(0, null) !== null || resume(0, one) !== one || resume(1, one).toString() !== "2" || resume(1, other) !== one || resume(3, other).toString() !== "3")
        throw new Error(`round ${i}`);
}
if (roundsOf(sum().next) > 1)
    throw new Error(`compiled again ${roundsOf(sum().next)} times`);
