//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--useDecimalReuse=0", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
//@ runDefault("--useGlobalInliningPlanner=0")
// Only in these modes: in others the code may not have reached the FTL. An object in each turn takes 32 bytes, and the heap counts in blocks, of up to 64 KB.
// What a function calls that many others call with a function of theirs is a guess.

load("./resources/decimal-rounds.js", "caller relative");
load("./resources/decimal-shared-helpers.js", "caller relative");

// No check fails for ever.
for (const [body, expected] of [["return helpers.replaces(list, add, x).add(add(x, x))", "-1.75"], ["return helpers.swaps(list, add, x, 0, list.other)", "0.25"]]) {
    const run = make(body), list = listOf(10);
    for (let i = 0; i < testLoopCount; ++i)
        run(list, x);
    if (String(run(list, x)) !== expected || roundsOf(run) > 1)
        throw new Error(`${body}: ${String(run(list, x))}, optimized again ${roundsOf(run)} times`);
}

// What is called is not always a function object.
for (const [name, other] of [["handsOnLate", new Proxy(subtract, { })], ["fold", Object]]) {
    const run = make(`return helpers.${name}(list, list.callable ?? (@), x)`), lists = [undefined, other].map(callable => Object.assign(listOf(10), { callable })), long = Object.assign(listOf(20000), { callable: undefined });
    for (let i = 0; i < testLoopCount / 2; ++i)
        run(lists[i & 1], x);
    const before = $vm.heapTotalBytesAllocated(), result = run(long, x), bytes = $vm.heapTotalBytesAllocated() - before;
    if (bytes >= 8 * long.length || roundsOf(run) > 1)
        throw new Error(`${name} with what is no function object: ${bytes} bytes, optimized again ${roundsOf(run)} times`);
}

// It is made elsewhere.
{
    const run = make("return helpers.foldWithMore(list, list.callable, x)"), adder = () => (a, b) => a.add(b), list = Object.assign(listOf(10), { callable: null });
    for (let i = 0; i < testLoopCount * 2; ++i) {
        list.callable = i & 63 ? adder() : Object;
        run(list, x);
    }
    if (roundsOf(run) > 1)
        throw new Error(`made elsewhere: optimized again ${roundsOf(run)} times`);
}

// The DFG code has seen only one of the objects that each call makes of a function.
for (const [name, first] of [["fold"], ["foldAgain"], ["foldAgain", subtract]]) {
    const run = make(`return helpers.${name}(list, list.first ?? (@), x)`), [short, long] = [[1, first], [20000]].map(([length, first]) => Object.assign(listOf(length), { first }));
    for (let i = 0; i < testLoopCount && !numberOfDFGCompiles(run); ++i)
        run(i & 1 ? short : Object.assign(listOf(1), { first: undefined }), x);
    if (first)
        run(short, x);
    run(long, x);
    run(long, x);
    const before = $vm.heapTotalBytesAllocated(), result = run(long, x), bytes = $vm.heapTotalBytesAllocated() - before;
    if (bytes >= 8 * long.length || roundsOf(run))
        throw new Error(`${name} of a long list: ${bytes} bytes, optimized again ${roundsOf(run)} times`);
}

// It has seen two often, and a third one once.
for (const [f, g] of [["add", "subtract"], ["(@)", "((a, b) => b.add(a))"]]) {
    const run = make(`return helpers.foldWithMore(list, list.length < 2 ? list.other : list.length & 16 ? ${f} : ${g}, x)`), rare = Object.assign(listOf(1), { other: a => a }), long = listOf(10000), longer = listOf(10016);
    let optimizedCalls = 0;
    for (let i = 0; i < testLoopCount / 5; ++i) {
        run(listOf(i ? i & 1 ? 10 : 16 : 1), x);
        if (numberOfDFGCompiles(run) && ++optimizedCalls >> 1 === 2) // The first call links it.
            run(rare, x);
    }
    const before = $vm.heapTotalBytesAllocated(), results = [run(long, x), run(longer, x)], bytes = $vm.heapTotalBytesAllocated() - before;
    if (bytes >= 16 * long.length)
        throw new Error(`${f}, ${g} and a third: ${bytes} bytes`);
}

// Other functions are left as they are.
{
    const other = () => $vm.ftlTrue(), run = Function("helpers", "other", "return list => [$vm.ftlTrue(), helpers.fold(list, other, 0)]")(helpers, other), list = [1, 2];
    noDFG(other);
    noInline(run);
    for (let i = 0; i < testLoopCount; ++i)
        run(list);
    if (String(run(list)) !== "true,false")
        throw new Error(`without Decimals: ${run(list)}`);
}

// The turns count, not only the calls.
for (const call of ["reduce(@, x)", "forEach(y => y.add(y))"]) {
    const run = make(`list.${call}; return $vm.dfgTrue() + $vm.ftlTrue()`), list = listOf(500);
    const calls = [0, 0, 0];
    for (let i = 0; i < testLoopCount && !calls[2]; ++i)
        ++calls[run(list, x)];
    if (calls[1] > 20 || !calls[2])
        throw new Error(`${call}: ${calls[1]} calls in DFG code`);
}
