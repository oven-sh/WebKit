//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100")
//@ runDefault
//@ runDefault("--useFTLJIT=0", "--useOSREntryToFTL=0")
//@ runDefault("--useFTLJIT=0", "--useOSREntryToDFG=0")
// Only in these modes: others compile at other times.
// The errors begin once the DFG has compiled the loop.

load("./resources/decimal-rounds.js", "caller relative");

function run(list, n) {
    let total = new Decimal(0), isOptimized = 0, turnsOutside = 0;
    for (let i = 0; i < n; ++i) {
        isOptimized |= $vm.dfgTrue();
        turnsOutside += !$vm.dfgTrue();
        try {
            total = total.add(new Decimal(list[isOptimized & !(i & 63)]));
        } catch { }
    }
    return [turnsOutside, total];
}
noInline(run);

const turns = testLoopCount * 20, canEnter = $vm.useDFGJIT() && jscOptions().useOSREntryToDFG;
const [turnsOutside] = run(["1", ""], turns);
if (canEnter && turnsOutside > turns / 2)
    throw new Error(`${turnsOutside} of ${turns} turns are not optimized`);

// No loop follows the catch.
function parse(text) {
    try {
        return new Decimal(text).isNaN();
    } catch {
        return $vm.dfgTrue();
    }
}
noInline(parse);

for (let i = 0; i < 500; ++i)
    parse("1");
for (let i = 0; i < 500; ++i)
    parse("");
if (canEnter ? !parse("") : roundsOf(parse))
    throw new Error(`the catch is not optimized, the function ${roundsOf(parse)} times more`);
