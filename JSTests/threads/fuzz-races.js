//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--maxPerThreadStackUsage=400000", "--sleepAroundThreadLocks=1000")
load("./resources/race-fuzzer.js", "caller relative");

fuzzRaces({ seed: 1, rounds: 150, iterations: 100 });
