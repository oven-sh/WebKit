//@ slow!
//@ $skipModes.merge(%w[default no-jit-destroy-vm small-heap collect-continuously].map(&:to_sym)) # It needs the DFG,
//@ $skipModes.merge(THREADS_JIT_MODES.keys.grep_v(/warm-no-cjit/).map(&:to_sym)) # filled inline caches and no compiler thread.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=500", "--maximumFunctionForCallInlineCandidateBytecodeCostForFTL=500")
load("./resources/sample-of-interleavings.js", "caller relative");

sampleInterleavings("pinned-other-kinds");
