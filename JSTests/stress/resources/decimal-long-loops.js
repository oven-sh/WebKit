if (!$vm.useFTLJIT())
    quit();

const x = new Decimal(1), short = [x, x], long = new Array(10000).fill(x);
let texts = 0; // Functions of one text share their profiles.

// The tiers in which the turns of one call run. The loop is not optimized by itself.
function test(padding, turn, body, expectedTiers, expected, prepare = () => { }, declarations = "") {
    let tiers = "";
    const seen = { note(tier) { if (!tiers.endsWith(tier)) tiers += tier; } }, make = text => Function("seen", `return ${text}; // ${++texts}`)(seen);
    const fold = make(`(list, f, x) => { ${"seen.p = 0;".repeat(padding)} for (let i = 0; i < list.length; ++i) { seen.note($vm.ftlTrue() ? 2 : +$vm.dfgTrue()); x = f(x, list[i]); } return x; }`), f = make(`(a, b) => ${turn}`);
    const run = Function("fold", "f", "one", `${declarations} return (list, x) => { ${body} }; // ${++texts}`)(fold, f, x);
    noDFG(fold);
    noInline(seen.note);
    noInline(run);
    prepare(fold, f);
    for (let i = 0; i < testLoopCount && tiers !== "1"; ++i) {
        tiers = "";
        run(short, x);
    }
    const result = run(long, x);
    if (tiers !== expectedTiers || String(result) !== expected || roundsOf(run))
        throw new Error(`${padding}; ${turn}; ${body}: tiers ${tiers}, ${String(result)}, optimized again ${roundsOf(run)} times`);
}
