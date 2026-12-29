//@ requireOptions("--useControlFlowProfiler=true", "--useTypeProfiler=true")
load("./resources/coverage-counters.js", "caller relative");

// A counter has no text, so it neither starts nor ends a basic block.
for (const marked of [
    `function (a) { @2 @!1 if (a) @1 a++; @2 }`,
    `function (a) { @2 @!1 if (a) { @1 return 1; @0 } @1 return 2; }`,
    `function (a) { @2 if (a) @1 a++; else @1 @!1 if (a) @0 a--; @2 return a; }`,
    `function (a) { @2 while (a--) { @1 } @2 }`,
    `function (a) { @2 return @2 a && @1 (a ? @1 (1) : @0 (2)); }`,
    `function (a, b = @2 (a || @1 1)) { @2 switch (a) { case 0: @1 case 2: @1 } @2 }`,
    `function (a) { @2 try { @2 a.b.c; @0 } catch { @2 } finally { @2 } @2 }`,
]) {
    test(marked, [0], [1]);
    const { source, places, expected } = parse(`(${marked})`);
    const [plain, counted] = [new Uint32Array(), places].map((places) => {
        const f = $vm.evaluateWithCoverage(source, places, expected.length);
        call(f, [[0], [1]]);
        const text = f.toString().slice("function ".length);
        return [...text].map((_, i) => $vm.basicBlockExecutionCount(f, text.slice(i)));
    });
    shouldBe(counted, plain, marked);
}
