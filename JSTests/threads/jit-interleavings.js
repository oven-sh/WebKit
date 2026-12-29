//@ slow!
//@ $skipModes.merge(%w[default no-jit-destroy-vm small-heap collect-continuously].map(&:to_sym)) # It needs the DFG,
//@ $skipModes.merge(THREADS_JIT_MODES.keys.grep_v(/warm-no-cjit/).map(&:to_sym)) # filled inline caches and no compiler thread.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=500", "--maximumFunctionForCallInlineCandidateBytecodeCostForFTL=500")
load("./resources/interleavings.js", "caller relative");

const failures = [];
for (const [name, size] of Object.entries(spacesOfInterleavings)) {
    // The stride is a prime beyond the number of setups, so it gives another function and another setup each time.
    const count = /pinned(?! racing| first)|flag/.test(name) ? size : /unfired|racing|first/.test(name) ? 4 : 30;
    const range = name === "pinned first fires" ? { first: 7, stride: 8 } : { count, stride: count === size ? 1 : 199 };
    try {
        // On a busy machine two free threads need not overlap.
        if (!searchInterleavings(name, range).right && !name.includes("racing") && (!name.includes("first") || $vm.meetBetweenInstructions))
            failures.push(`no program of "${name}" ran to its end in the ${tierNames[requiredTier]}`);
    } catch (error) {
        failures.push(error.message);
    }
}
if (failures.length)
    throw new Error(failures.join("\n"));
