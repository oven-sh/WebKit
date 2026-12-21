//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
//@ runFTLNoCJIT("--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=0", "--maximumFunctionForCallInlineCandidateBytecodeCostForFTL=0")
// Only in these modes: others compile again on purpose.
// Code that is entered in a loop learns of its wrong guesses too.

load("./resources/decimal-rounds.js", "caller relative");

const decimal = new Decimal(1);
const other = new Intl.Locale("en");
let numberOfFunctions = 0;

for (const [body, usual, rare] of [
    ["count += x < x", decimal, 1],
    ["count += x == y", decimal, other],
    ["count += x == y", { }, other],
    ["count += x == y", other, decimal],
    ["if (isRare) count += usual == x", decimal, null],
]) {
    const run = Function("list", "usual", "n", `let count = 0; for (let i = 0; i < n; ++i) { const isRare = (i & 8191) == 8000, x = list[+isRare], y = list[2 + isRare]; ${body}; } return count; // ${numberOfFunctions++}`);
    noInline(run);
    run([usual, rare, usual, rare], usual, testLoopCount * 100);
    const compiles = numberOfDFGCompiles(run);
    if (compiles > 4 && compiles < 1000)
        throw new Error(`${body}: compiled ${compiles} times`);
}

// One operator after the other.
for (const [usual, rare] of [[{ }, other], [other, decimal]]) {
    const operators = [0, 1, 2, 3, 4, 5].map(k => `{ const x = list[+(which == ${k})], y = list[2 + (which == ${k})]; result = x == y; }`);
    const run = Function("list", "n", `let result; for (let i = 0; i < n; ++i) { const which = (i & 8191) == 8000 ? (i >> 13) % 6 : -1; ${operators.join(" ")} } return result; // ${numberOfFunctions++}`);
    noInline(run);
    run([usual, rare, usual, rare], testLoopCount * 100);
    if ($vm.useFTLJIT() && roundsOf(run) > 2)
        throw new Error(`optimized again ${roundsOf(run)} times`);
}
