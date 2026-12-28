//@ skip if !$jitTests
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDFGJIT=0", "--thresholdForJITAfterWarmUp=10", "--useDollarVM=1", "--maxPerThreadStackUsage=400000")
load("./resources/race-fuzzer.js", "caller relative");

fuzzRaces({ seed: 1, rounds: 150, iterations: 100 });
