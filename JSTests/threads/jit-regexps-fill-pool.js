//@ slow!
//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useJSThreadInlineJoin=0", "--jitMemoryReservationSize=268435456")
//@ run("default")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Their code would take more than half of the pool.
const patterns = Array.from({ length: 30000 }, (_, i) => new RegExp(`(?:Mozilla|Opera)${i}/(\\d+)\\.(\\d+) \\(([^;)]+);\\s*(Android|iPhone|Win[a-z]+)[^)]*\\)`, "i"));

requiredTier = 2;
new Thread(() => {
    // They have code for some kinds of match when they are refused more.
    for (const suffix of ["", "\u2603"]) {
        patterns.forEach((pattern, i) => shouldBe(pattern.exec(`Opera${i}/5.0 (Linux; Android 10)${suffix}`)[4], "Android"));
        patterns.forEach((pattern, i) => shouldBe(pattern.test(`Opera7/5.0 (Linux; Android 10)${suffix}`), i === 7));
    }
    shouldReachTier("a new function", () => currentTier());
}).join();
