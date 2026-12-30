// How often optimized code was thrown away. reoptimizationRetryCount() has only the times that make the next wait longer.
function roundsOf(f) {
    const compiles = numberOfDFGCompiles(f), cannotCompile = 1000000;
    return compiles == cannotCompile ? 0 : compiles - /(DFG|FTL)Function/.test($vm.codeBlockFor(f));
}
