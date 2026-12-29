//@ skip unless $jitTests and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useFTLJIT=1", "--useConcurrentJIT=0", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=500", "--maximumFunctionForCallInlineCandidateBytecodeCostForFTL=500", *WARM_OPTIONS)
load("./resources/harness.js", "caller relative");

// In reduce(), CSE replaces `array[i]` by the load of `i in array`. reduce() has optimized code of its own, so only an exit of the
// function that inlines it can teach the profile of `array[i]` the types that its samples have missed.
const compilations = [];
for (let length = 4; length <= 10; ++length) {
    const sum = createGlobalObject().loadString(`(() => {
        const add = (a, b) => a + b, integers = [${Array.from({ length }, (_, i) => i + 1)}];
        const arrays = [integers, integers.map(x => x + 0.5), [1, "b", null, 4]];
        return i => arrays[i % 3].reduce(add, 0);
    })()`);
    const expected = [length * (length + 1) / 2, length * (length + 2) / 2, "1bnull4"];
    function repeat() {
        for (let i = 0; i < 20000; ++i)
            shouldBe(sum(i), expected[i % 3]);
    }
    noInline(sum);
    noDFG(repeat);
    repeat();
    compilations.push(numberOfDFGCompiles(sum));
}
assert(compilations.every(count => count <= 5), `compilations: ${compilations}`);
