//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--maxPerThreadStackUsage=400000")
load("./resources/tiers.js", "caller relative");
load("./resources/race-fuzzer.js", "caller relative");

// fuzz-races.js is for the interpreter.
if (requiredTier) {
    const counts = fuzzRaces({ seed: 1000, rounds: 60, iterations: 200, tier: requiredTier });
    // The races make much of the code exit and be thrown away. A round does not wait for compiler threads.
    if (!jscOptions().useConcurrentJIT && counts[requiredTier] * 10 <= counts.reduce((sum, count) => sum + count))
        throw new Error(`too few operations ran in the ${tierNames[requiredTier]}: ${counts}`);
}
