//@ skip unless $jitTests and $isFTLPlatform and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0", "--useFTLJIT=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=5000")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

requiredTier = 3;
const onThread = func => new Thread(func).join();

// The exit makes an array from a literal that has become one of doubles only on the VM that compiled the code.
{
    const sum = (a, b, c) => a + b + c;
    function literal(escapes, x) {
        const array = [1, 2, 3];
        if (escapes)
            return array;
        const next = x.value + 1;
        return sum(...array) + next;
    }
    const outer = x => literal(false, x) && +currentTier();
    noInline(outer);
    const warm = () => shouldReachTier("a literal", () => outer({ value: 1 }));

    onThread(() => outer({ value: 1 }));
    for (let i = 0; i < 20; ++i)
        literal(true)[0] = 0.5;
    warm();
    onThread(() => {
        warm();
        outer({ value: 0x7fffffff });
        shouldBe(literal(true).indexOf(2), 1);
        shouldBe(literal(true).join(), "1,2,3");
    });
}

// The exits of nested calls make the VM leave the code, and the outer call goes on in it.
{
    function nest(operand, turns, callback) {
        let tier = operand + 1;
        callback();
        do
            tier = currentTier();
        while (--turns > 0 & tier < 3);
        return tier;
    }
    let exits = 0;
    function callback() {
        const count = exits;
        exits = 0;
        for (let i = 0; i < count; ++i)
            nest("a", 0, callback);
    }
    [nest, callback].forEach(func => noInline(func));

    onThread(() => nest(0, 3, callback));
    while (nest(0, 3, callback) < 2) { }
    exits = 120;
    shouldBe(nest(0, 1000000, callback), 3);
}
