//@ skip unless $jitTests and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useFTLJIT=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000")
load("./resources/harness.js", "caller relative");

// A site that is megamorphic in Baseline code sees one structure at a time later. After an exit it stops speculating on that.
const symbol = Symbol(), crowd = Array.from({ length: 30 }, (_, i) => ({ ["p" + i]: 1, [symbol]: 1 }));
function get(o) { return o[symbol]; }
noInline(get);
for (let i = 0; i < 70; ++i)
    get(crowd[i % 30]);
for (const o of crowd.slice(0, 6)) {
    for (let i = 0; i < 10 * testLoopCount; ++i)
        get(o);
}
assert(numberOfDFGCompiles(get) <= 3, `${numberOfDFGCompiles(get)} compilations`);
