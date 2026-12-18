//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--osrExitCountForReoptimization=10", "--usePolyvariantDevirtualization=0", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=170")
//@ runDefault
//@ runDefault("--thresholdForFTLOptimizeAfterWarmUp=10000000")
// Only in these modes: in others the code may not have reached its tier.
// A catch in a part of the caller is no way back into its code. The functions are not optimized by themselves, so the tier of one tells whether it is such a part.

load("./resources/decimal-rounds.js", "caller relative");

if (!$vm.useFTLJIT())
    quit();

const one = new Decimal(1), bad = new Decimal(1), isFTL = jscOptions().thresholdForFTLOptimizeAfterWarmUp === 1000;
const note = "seen.tier = $vm.dfgTrue() + $vm.ftlTrue();", check = "if (b === bad) throw 0;", padding = "seen.p = 0;".repeat(7);
const others = Array.from({ length: 12 }, (_, i) => Function(`return ${i}`));
let texts = 0; // Functions of one text share their profiles.

function test(staysPart, rounds, length, callsPerCatch, expected, { fold, f, g = "() => { }", body = "return fold(list, f, x)", isShared, turnsBefore = 0 }) {
    const seen = { tier: 0, p: 0 }, parts = { };
    for (const [name, text] of Object.entries({ g, f, fold })) {
        parts[name] = Function("seen", "bad", "g", `return ${text}; // ${++texts}`)(seen, bad, parts.g);
        noDFG(parts[name]);
    }
    for (let i = 0; isShared && i < 200; ++i)
        parts.fold([one, one], others[i % others.length], one);
    const run = Function("fold", "f", "g", `return (list, x) => { ${body} }; // ${++texts}`)(parts.fold, parts.f, parts.g), good = new Array(length).fill(one), lists = [[...good, bad], good];
    noInline(run);
    for (let i = 0; i < testLoopCount && seen.tier !== (isFTL ? 2 : 1); ++i)
        run(good, one);
    const wasPart = !!seen.tier;
    for (let i = 0; isFTL && i < turnsBefore / length; ++i)
        run(good, one);
    for (let i = 0; i < (turnsBefore ? testLoopCount / 10 : testLoopCount * 3 / length); ++i)
        run(lists[i % callsPerCatch ? 1 : 0], one);
    const result = run(lists[0], one);
    run(good, one);
    if (!wasPart || !!seen.tier !== staysPart || String(result) !== expected || roundsOf(run) !== rounds || !numberOfDFGCompiles(run))
        throw new Error(`${length}, ${callsPerCatch}: ${wasPart}, ${seen.tier}, ${String(result)}, optimized again ${roundsOf(run)} times; ${[fold, f, g, body].join("; ").replaceAll(padding, "")}`);
}

const loop = "for (let i = 0; i < list.length; ++i)", plain = `(list, f, x) => { ${padding} ${loop} x = f(x, list[i]); return x; }`, throws = `(a, b) => { ${check} return a.add(b); }`;
const tolerant = `b => { ${note} try { ${check} } catch { } return b; }`;
for (const [parts, extra] of [
    [{ fold: `(list, f, x) => { ${note} ${padding} ${loop} { try { x = f(x, list[i]); } catch { } } return x; }`, f: throws }, 1],
    [{ fold: `(list, f, x) => { ${note} try { for (const y of list) x = f(x, y); } catch { } return x; }`, f: throws }, 1],
    [{ fold: plain, f: `(a, b) => { ${note} try { ${check} return a.add(b); } catch { return a; } }` }, 1],
    [{ fold: plain, f: `(a, b) => { ${note} try { ${check} a = a.add(b); } finally { return a; } }` }, 1],
    [{ fold: plain, f: "(a, b) => { g(b); return a.add(b); }", g: `async b => { ${note} ${check} }` }, 2],
    [{ fold: plain, f: "(a, b) => a.add(g(b))", g: tolerant }, 2],
    [{ fold: plain, f: "(a, ...rest) => a.add(g(...rest))", g: tolerant }, 2],
    [{ fold: plain, f: `(a, b) => { ${note} try { return a.add(g(b === bad)); } catch { return a; } }`, g: "isBad => new Decimal(isBad ? 'bad' : '1')" }, 1],
]) {
    test(false, 1, 5, 1, String(5 + extra), parts);
    test(true, 0, 100, 5, String(100 + extra), parts);
}

// It is only a guess what is called.
for (const fold of isFTL ? ["(a, f, b) => b ? f(a, b) : a", "(a, f, b) => f(a, b)"] : [])
    test(false, 1, 5, 1, "6", { fold, f: `(a, b) => { ${note} try { ${check} return a.add(b); } catch { return a; } }`, body: `${loop} x = fold(x, f, list[i]); return x`, isShared: true });

// The rest stays a part.
test(true, 1, 5, 1, "7", { fold: `(list, f, x) => { ${note} for (const y of list) x = f(x, y); return x; }`, f: "(a, b) => a.add(g(b))", g: `b => { try { ${check} } catch { } return b; }` });
// So does what the function calls itself.
test(true, 1, 5, 1, "7", { fold: plain, f: `(a, b) => { try { ${check} return a.add(b); } catch { return a; } }`, g: tolerant, body: "return fold(list, f, x).add(g(x))" });
// The caller is the one that catches.
test(true, 0, 5, 1, "1", { fold: `(list, f, x) => { ${note} for (const y of list) x = f(x, y); return x; }`, f: throws, body: "try { return fold(list, f, x); } catch { return x; }" });
for (const steps of [`try { g(); } catch { } ${check}`, `${check} try { g(); } catch { }`])
    test(true, 0, 5, 1, "1", { fold: plain, f: `(a, b) => { ${note} ${steps} return a.add(b); }`, body: "try { return fold(list, f, x); } catch { return x; }" });
// Calls of itself are turns.
if (isFTL)
    test(true, 0, 100, 1, "102", { fold: plain, f: "(a, b) => a.add(g(b, 3))", g: `function g(b, n) { "use strict"; ${note} try { if (!n && b === bad) throw 0; } catch { } return n ? g(b, n - 1) : b; }` });
// Other functions are left as they are.
test(true, 0, 5, 1, "1", { fold: `(list, f, x) => { ${loop} x = f(x, list[i]); return x; }`, f: "(a, b) => g(b)", g: tolerant, body: "return fold(list, f, 0)" });
// Also where a function with Decimals was called last. What a function has met is noted for those of the same text in other realms too.
if (!isFTL) {
    const seen = { }, [inOtherRealm, apply] = [createGlobalObject(), globalThis].map(realm => realm.Function("f", "b", "return f(b);")), g = Function("seen", "bad", `return ${tolerant}`)(seen, bad), run = b => apply(g, b);
    const warmUp = (f, ...rest) => { for (let i = 0; i < testLoopCount; ++i) f(...rest); };
    noDFG(g);
    noDFG(warmUp);
    noInline(run);
    for (const [f, ...rest] of [[inOtherRealm, b => b.add(b), one], [inOtherRealm, b => b, one], [apply, b => b.add(b), one], [run, one], [run, bad], [run, one]])
        warmUp(f, ...rest);
    if (!seen.tier || roundsOf(run))
        throw new Error(`another constant: ${seen.tier}, optimized again ${roundsOf(run)} times`);
}

// A long time without a catch is not held against those that follow.
test(false, 1, 5, 1, "7", { fold: plain, f: "(a, b) => a.add(g(b))", g: tolerant, turnsBefore: testLoopCount * 30 });
