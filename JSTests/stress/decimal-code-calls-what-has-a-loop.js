//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=200", "--globalInliningPlanBudgetForDFG=700")
//@ runDefault
//@ runDefault("--useGlobalInliningPlanner=0", "--useLazyCatchLiveness=0")
//@ runDefault("--useFTLJIT=0")
//@ runDefault("--maximumFTLCandidateBytecodeCost=1")
// Only in these modes: in others the code may not have reached its tier.
// DFG code leaves a loop with Decimals to the function that has it, which can get to the FTL. But it takes in a loop that it gives a function with Decimals.

if (!$vm.useDFGJIT())
    quit();

const hasFTL = $vm.useFTLJIT(), tier = "$vm.dfgTrue() + $vm.ftlTrue()", DFG = 1, FTL = 2;
const x = new Decimal(1), add = (a, b) => a.add(b), holder = { add, twice: a => a.add(a), p: 0 };
holder.add = add; // No constant.
let texts = 0; // Functions of one text share their profiles.
const make = (text, callee) => Function("callee", "one", "add", `const handOn = (holder, f, x) => holder.none ?? callee(holder, f, x); return ${text}; // ${++texts}`)(callee, x, add);

// The callee is not optimized by itself, so its tier tells whether it is a part of the caller.
function inlinedCalls(callerTier, parameters, body, call, prepare = () => { }) {
    const callee = make(`function (${parameters}) { ${body}; return { tier: ${tier} }; }`), caller = make(`function (x, holder) { let count = 0; ${call}; return [${tier}, count]; }`.replaceAll(/#([^#]*)#/g, "count += $1.tier ? 1 : 0"), callee);
    noDFG(callee);
    noInline(caller);
    prepare(callee, caller);
    let result;
    for (let i = 0; i < testLoopCount && result?.[0] !== callerTier; ++i)
        result = caller(x, holder);
    if (result[0] !== callerTier)
        throw new Error(`${call}; ${body.slice(-60)}: in tier ${result[0]}`);
    return result[1];
}
function test(expected, ...rest) {
    if (inlinedCalls(DFG, ...rest) !== +expected)
        throw new Error(`${rest[2]}; ${rest[1].slice(-60)}: expected ${expected}`);
}

const loop = "for (let i = 0; i < 3; ++i) x = x.add(x)", padding = "holder.p = 0;", fold = "for (let i = 0; i < 3; ++i) x = f(x, x);", large = padding.repeat(25) + fold;

// The first compilation finds that the caller cannot get to the FTL.
if (jscOptions().maximumFTLCandidateBytecodeCost === 1) {
    const callee = make(`function (holder, f, x) { ${large} return ${tier}; }`), caller = make("function (holder, x, y) { return [y + y, callee(holder, add, x)]; }", callee);
    noDFG(callee);
    noInline(caller);
    const seen = [1, "a"].map(y => {
        for (let i = 0; i < testLoopCount; ++i)
            caller(holder, x, y);
        return caller(holder, x, y)[1];
    });
    if (String(seen) !== (hasFTL ? "1,0" : "0,0") || numberOfDFGCompiles(caller) !== 2)
        throw new Error(`without FTL code: ${seen}`);
    quit();
}

test(!hasFTL, "x", loop, "#callee(x)#");
test(!hasFTL, "x, n", "while (n--) x = x.add(x)", "#callee(x, 3)#");
test(!hasFTL, "x", loop, "#callee.call(add, x)#");
test(true, "x", loop, "#callee(x)#", noFTL);
test(true, "x", "x = x.add(x)", "#callee(x)#");
test(true, "n", "for (let i = 0; i < 3; ++i) n += Math.abs(n)", "#callee(3)#");
test(true, "x, f", "for (let i = 0; i < 3; ++i) x = x.add(f(x))", "#callee(x, holder.twice.bind())#");
if (hasFTL && !inlinedCalls(FTL, "x", loop, "#callee(x)#"))
    throw new Error("FTL code takes it in");

// What is called anyway leaves the budget to others.
{
    const sum = make(`function (x) { ${loop}; }`);
    noDFG(sum);
    test(true, "holder", "holder.p = 0;".repeat(18), "holder.sum(x);".repeat(hasFTL ? 20 : 0) + "#callee(holder)#", () => { holder.sum = sum; });
}

// Its optimized code has the Decimals of what it calls.
if (hasFTL) {
    const callee = make("(x, holder) => { for (let i = 0; i < 3; ++i) x = holder.twice(x); return $vm.ftlTrue(); }"), caller = make("(x, holder) => callee(x, holder)", callee);
    noInline(caller);
    noFTL(caller);
    for (const f of [callee, caller]) {
        const warmUp = make("(x, holder) => { for (let i = 0; i < testLoopCount; ++i) callee(x, holder); }", f);
        noDFG(warmUp);
        warmUp(x, holder);
    }
    if (!caller(x, holder))
        throw new Error("not called");
}

// Over the limit.
for (const call of ["#callee(holder, add, x)#", "#callee(holder, (a, b) => a.add(b), x)#", "#callee(holder, add, holder.none ?? x)#", "const f = (a, b) => a.add(b); if (holder.none) return; #callee(holder, f, x)#",
    "const f = (a, b) => a.add(b); if (holder.none) return; const g = f; if (holder.none) return; #callee(holder, g, x)#", "if (holder.none) return; #callee(holder, f, x)#; function f(a, b) { return a.add(b); }",
    "#callee(holder, holder.add, one)#", "#callee(holder, holder.add, new Decimal(1))#", "#handOn(holder, add, x)#"])
    test(hasFTL, "holder, f, x", large, call);
for (const call of ["#callee(holder, holder.add, x)#", "#callee(holder, (a, b) => b, x)#", `#callee(holder, (a, b) => { ${"b = a.add(b);".repeat(15)} return b; }, x)#`, "#new callee(holder, add, x)#",
    "let f = add; if (holder.none) return; f = holder.add; if (holder.none) return; #callee(holder, f, x)#", "#callee.call(add, holder, holder.add, x)#"])
    test(false, "holder, f, x", large, call);
test(false, "holder, f, x", padding.repeat(25) + "x = f(x, x)", "#callee(holder, add, x)#");
test(false, "holder, f, x", padding.repeat(50) + fold, "#callee(holder, add, x)#");
test(false, "holder, f, x", large, "#callee(holder, add, x)#", noInline);
test(false, "holder, f, x", large, "#callee(holder, add, x)#", (callee, caller) => noFTL(caller));
test(false, "holder, f, x", large, `Math.abs(${"add, ".repeat(30)}); #handOn(...[holder, holder.add, x])#`);
test(false, "holder, f, x, depth", fold + "if (depth) return holder.self(holder, f, x, depth - 1)", "#callee(holder, add, x, 2)#", callee => { holder.self = callee; });
test(false, "holder, x", padding.repeat(25) + "for (let i = 0; i < 3; ++i) holder.p = x", "#callee(holder, one)#");

if (!hasFTL)
    quit();

test(3, "holder, f, x", large, "#callee(holder, add, x)#;".repeat(10));
test(jscOptions().useGlobalInliningPlanner ? 2 : 3, "holder, f, x", padding.repeat(35) + fold, "const f = (a, b) => a.add(b).add(b).add(b);" + "#callee(holder, f, x)#;".repeat(10));
holder.small = make(`function (f, x) { ${fold} }`);
test(true, "holder, f, x", large, "holder.small(add, x);".repeat(20) + "#callee(holder, add, x)#");

// Global code that has caught something may never get to the FTL.
test(true, "holder, f, x", large, "const f = (a, b) => a.add(b); try { if (holder.p = !holder.p) throw 0; } catch { } #callee(holder, f, x)#");
for (const [before, expected] of [["", "1,2"], ["try { } catch { }", "1,2"], ["try { if (!holder.p) throw 0; } catch { }", "0,2"]]) {
    globalThis.callee = make(`function (holder, f, x) { ${large} return ${tier}; }`);
    noDFG(callee);
    const seen = loadString(`{ ${before} const seen = [0, 0, 0]; for (let i = 0; i < testLoopCount * 5; ++i) { const tier = ${tier}; seen[tier] = callee(holder, (a, b) => a.add(b), x); } seen; }`);
    if (String(seen.slice(DFG)) !== expected)
        throw new Error(`${before}: ${seen}`);
}
