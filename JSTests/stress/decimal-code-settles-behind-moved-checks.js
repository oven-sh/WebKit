//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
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
const inBranch = body => `for (const y of list) { for (let i = 0; i < n / list.length; ++i) { ${body} } }`;
const nowAndThen = body => `for (let i = 0; i < n; ++i) { const isRare = (i & 8191) == 8000; ${body} }`;
for (const [limit, body, ...list] of [
    [1, inBranch("if (y) total = total.add(y); else total = total.add(x);"), new Decimal(1), null, null, null],
    [1, inBranch("if (y) count += y.a; total = total.add(x);"), usual, null, null, null],
    [1, inBranch("if (y && x.lessThan(y)) ++count; else --count;"), new Decimal(1), null, null, null],
    [1, inBranch("if (y !== list[1]) count = new Decimal(y); else count = x;"), "1", "", "", ""],
    [2, nowAndThen("const y = list[+isRare]; total = total.add(x); if (y !== rare) count += y.a + y.b + y.c;"), usual, rare],
    [2, nowAndThen("const y = list[+isRare].y; total = total.add(x); if (y !== rare) count += y.a + y.b + y.c;"), { y: usual }, { y: rare }],
    // The check has the origin of the return, which has no inline cache to wait for.
    [1, nowAndThen("const y = pick(list, isRare); total = total.add(x); if (y !== rare) count += y.a + y.b + y.c;"), usual, rare],
    [2, nowAndThen("const options = { digits: 1 }; change(options, isRare); count = x.toFixed(options);")],
]) {
    const run = Function("x", "list", "n", `let total = x, count = 0; ${body} return [total, count];`);
    noInline(run);
    run(new Decimal(1), list, testLoopCount * 40);
    if ($vm.useFTLJIT() && reoptimizationRetryCount(run) > limit)
        throw new Error(`${body}: optimized again ${reoptimizationRetryCount(run)} times`);
}
