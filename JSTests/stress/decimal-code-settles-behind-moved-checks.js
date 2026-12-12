//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100")
//@ runDefault
// Only in this mode: others compile again on purpose.
// No profile shows the failure of a check that was moved away from what it is for. Code that is entered in a loop learns of it too.

const usual = { a: 1, b: 1, c: 1 }, rare = { };
const pick = (list, isRare) => list[+isRare];
function change(options, isRare) {
    if (isRare)
        options.roundingMode = "floor";
}
noInline(change);
noDFG(change);
change({ digits: 1 }, true);
const inBranch = body => `for (const y of list) { for (let i = 0; i < n / list.length; ++i) { ${body} isBack = $vm.ftlTrue(); } }`;
const nowAndThen = body => `for (let i = 0; i < n; ++i) { const isRare = i > n / 8 & (i & 2047) == 2000; ${body} isBack = $vm.ftlTrue(); }`;
for (const [limit, body, ...list] of [
    [1, inBranch("if (y) total = total.add(y); else total = total.add(x);"), new Decimal(1), null, null, null],
    [1, inBranch("if (y) count += y.a; total = total.add(x);"), usual, null, null, null],
    [1, inBranch("if (y && x.lessThan(y)) ++count; else --count;"), new Decimal(1), null, null, null],
    [1, inBranch("if (y !== list[1]) count = new Decimal(y); else count = x;"), "1", "", "", ""],
    [1, nowAndThen("const y = list[+isRare]; total = total.add(x); if (y !== rare) count += y.a + y.b + y.c;"), usual, rare],
    [1, nowAndThen("const y = list[+isRare].y; total = total.add(x); if (y !== rare) count += y.a + y.b + y.c;"), { y: usual }, { y: rare }],
    [1, nowAndThen("const y = pick(list, isRare); total = total.add(x); if (y !== rare) count += y.a + y.b + y.c;"), usual, rare],
    [2, nowAndThen("const options = { digits: 1 }; change(options, isRare); count = x.toFixed(options);")],
]) {
    const run = Function("x", "list", "n", `let total = x, count = 0, isBack; ${body} return [isBack, total, count];`);
    noInline(run);
    const [isBack] = run(new Decimal(1), list, testLoopCount * 40);
    if ($vm.useFTLJIT() && (!isBack || reoptimizationRetryCount(run) > limit))
        throw new Error(`${body}: ${isBack}, optimized again ${reoptimizationRetryCount(run)} times`);
}

// In an argument that held a number, the total is not known to be a cell.
{
    function run(x, list, n, total) {
        let isBack;
        total = x;
        for (let j = 0; j < n; j += 20) {
            const isRare = j > n / 8 & j % 2060 == 0;
            total = j & 4 ? list[isRare] : list[isRare + 2];
            for (let i = 0; i < 20; ++i) {
                if (total)
                    total = total.add(x);
            }
            isBack = $vm.ftlTrue();
        }
        return isBack;
    }
    noInline(run);
    const x = new Decimal(1);
    const isBack = run(x, [x, null, x, null], testLoopCount * 40, 0);
    if ($vm.useFTLJIT() && (!isBack || reoptimizationRetryCount(run) > 1))
        throw new Error(`argument: ${isBack}, optimized again ${reoptimizationRetryCount(run)} times`);
}
