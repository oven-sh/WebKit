//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useControlFlowProfiler=1")
load("./resources/harness.js", "caller relative");

function choose(index) {
    if (index === 0)
        return "first";
    if (index === 1)
        return "second";
    if (index === 2)
        return "third";
    return "never";
}

inParallel(3, index => {
    for (let i = 0; i < 100; ++i)
        new Function("x", `return x ? ${i} : ${index};`)(i);
    return choose(index);
});

for (const name of ["first", "second", "third"])
    assert($vm.hasBasicBlockExecuted(choose, `return "${name}"`), name);
assert(!$vm.hasBasicBlockExecuted(choose, `return "never"`));
