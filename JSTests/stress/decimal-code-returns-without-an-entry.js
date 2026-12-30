//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10")
//@ runDefault
// Only in this mode: others compile again on purpose.
// Short calls make a replacement alone. If that has nothing to learn, the DFG code that it replaced goes on to make an entry.

load("./resources/decimal-rounds.js", "caller relative");

const x = new Decimal(1), turns = testLoopCount * 5;
function fail(shouldThrow) {
    if (shouldThrow)
        throw new Error;
}
noInline(fail);
const swallow = shouldThrow => { // It is inlined. Exits for exceptions do not count.
    try {
        fail(shouldThrow);
    } catch { }
};

const list = Object.assign([2, -2], {
    object: Object.create({ value: 1 }),
    count(n) {
        let i = 0;
        while (i < n)
            ++i;
        return i;
    },
});
noDFG(list.count);

function compile(name, start, body) {
    const run = Function("x", "list", "n", "when", "call", `
        // ${name}
        let total = x;
        const result = { value: 0, isOptimized: false, isInFTL: false };
        ${start}
        for (let i = 0; i < n; ++i) {
            ${body}
            total = total.add(x);
            result.isOptimized = $vm.dfgTrue();
            result.isInFTL = $vm.ftlTrue();
        }
        return [result, total];`);
    noInline(run);
    const call = (n, when, check) => {
        const [result] = run(x, list, n, when, swallow);
        if (check && (!result.isInFTL || roundsOf(run)))
            throw new Error(`${name}: ${result.isInFTL}, optimized again ${roundsOf(run)} times`);
        return result;
    };
    const until = key => {
        let calls = 0;
        while (!call(9, -1)[key]) {
            if (++calls == turns)
                throw new Error(`${name}: ${key}`);
        }
        return calls;
    };
    return Object.assign(call, { until, rounds: () => roundsOf(run), counted: () => reoptimizationRetryCount(run) });
}

if ($vm.useFTLJIT()) {
    let run = compile("exception", "", "call(i == when);");
    run.until("isInFTL");
    run(turns, 5, true);

    // The checks are those of a loop that is inlined.
    run = compile("inlined loop", "const count = list.count;", "call(i == when); result.value = count(9);");
    run.until("isInFTL");
    run(turns / 5, 5, true);

    // The replacement goes meanwhile.
    run = compile("replacement goes", "if (when == -2) return [result, list.length];", "call(i == when); if (i == 60) list.replace();");
    list.replace = () => { };
    run(99, -1);
    run.until("isInFTL");
    list.replace = () => {
        for (let i = 0; i < 200; ++i)
            run(0, -2);
    };
    noInline(list.replace);
    if (!run(turns, 5).isInFTL)
        throw new Error("replacement goes");

    // One watchpoint takes both. What was only kept does not count.
    run = compile("watchpoint", "", "result.value = list.object.value;");
    run.until("isInFTL");
    Object.getPrototypeOf(list.object).value = 2;
    if (run.rounds() != 1)
        throw new Error(`watchpoint: optimized again ${run.rounds()} times`);

    // After two rounds that count the wait for the next is longer than the way, also if there is something to learn. Not after one.
    for (const counted of [2, 1]) {
        const names = Array.from({ length: 8 }, (_, i) => `object${counted}${i}`);
        for (const name of names)
            list[name] = Object.create({ [name]: 1, value: 1 });
        run = compile(`${counted} counted`, `result.value = ${names.map(name => `list.${name}.value`).join(" + ")};`, "result.value = list[+(i == when)] % 2;");
        for (const name of names) {
            run.until("isInFTL");
            if (run.counted() == counted)
                break;
            Object.getPrototypeOf(list[name]).value = 3;
        }
        const rounds = run.rounds();
        if (run.counted() != counted || !run(turns * 4, 5).isInFTL || run.rounds() != rounds + 2 - counted)
            throw new Error(`${counted} counted: optimized again ${rounds}, then ${run.rounds()} times`);
    }

    // What the DFG code did before does not count.
    run = compile("old exits", "result.value = list[+(when == -2)] % 2;", "call(i == when);");
    run.until("isOptimized");
    for (let i = 0; i < 9; ++i)
        run(1, -2);
    run.until("isInFTL");
    run(turns, 5, true);

    // The DFG code exits behind the check that has compiled the replacement.
    const upToReplacement = (name, body) => {
        let calls = 0;
        for (const twin of ["", " "]) {
            run = compile(name + twin, "", body);
            run.until("isOptimized");
            run(9, -2);
            for (let i = 1; i < calls; ++i)
                run(9, -1);
            calls ||= run.until("isInFTL");
        }
    };
    const oldExit = "result.value = list[+(when == -2 & i == 5)] % 2;";
    upToReplacement("once", `${oldExit} result.value = list[+(i == when)] % 2;`);
    run(turns, 30, true);

    // The code that follows learns of that, and not of what was before.
    upToReplacement("for good", `${oldExit} result.value = list[+(when > 0 & i >= when)] % 2;`);
    run(turns, 30);
    run.until("isInFTL");
    if (!run(9, 3).isInFTL || run(9, -2).isInFTL || run.rounds() != 1)
        throw new Error(`for good: optimized again ${run.rounds()} times`);

    // Nor if it is the replacement that exits.
    run = compile("replacement exits", "", `${oldExit} result.value = list[+(i == when)] % 2;`);
    run.until("isOptimized");
    run(9, -2);
    run.until("isInFTL");
    run(turns, 5);
    run.until("isInFTL");
    if (run(9, -2).isInFTL || run.rounds() != 1)
        throw new Error(`replacement exits: optimized again ${run.rounds()} times`);

    // Unless that comes again.
    for (const throws of [0, 1]) {
        upToReplacement(`again ${throws}`, `call(${throws} & when > 0 & i == 20); result.value = list[+(when == -2 & i == 5 | when > 0 & i >= when)] % 2;`);
        if (!run(turns * 4, 60).isInFTL || run.rounds() != 1)
            throw new Error(`again ${throws}: optimized again ${run.rounds()} times`);
    }
}
