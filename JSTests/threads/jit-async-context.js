//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// Each thread finds its own async context, in code that they share.
{
    const load = $vm.createBuiltin(`(function () { "use strict"; return @getInternalField(@asyncContext, 0); })`);
    const store = $vm.createBuiltin(`(function (value) { "use strict"; @putInternalField(@asyncContext, 0, value); })`);
    runOptimized((i, thread) => {
        const optimized = currentTier() >= requiredTier;
        const context = { thread };
        store(context);
        assert($vm.asyncContext() === context);
        $vm.setAsyncContext(i);
        shouldBe(load(), i);
        return optimized;
    });
    store(undefined);
}
