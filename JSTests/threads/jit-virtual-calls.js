//@ skip unless $jitTests and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useJSThreadInlineJoin=0", "--zeroExecutableMemoryOnFree=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A VM remembers where calls that are not linked went. It has to forget when the code is replaced, and when it dies.
const call = (func, argument) => func(argument);
noInline(call);

let made = 0;
function make()
{
    const id = ++made;
    const func = new Function("one", "missing", `return one ? one - 1 + currentTier() : missing ?? ${id};`);
    shouldBe(call(func), id);
    return { func, id };
}

function warm(entries)
{
    for (const { func, id } of entries) {
        let calls = 0;
        do {
            shouldBe(call(func), id);
            assert(++calls < 20000, "it was not optimized");
        } while (call(func, 1) < 2);
    }
}

function deoptimize(entries)
{
    for (const { func } of entries) {
        for (let exits = 0; call(func, 1) >= 2; call(func, "1"))
            assert(++exits < 1000, "the calls still go to the old code");
    }
}

// The root has the first copies. New ones get the addresses of the dead.
for (let round = 0; round < 6; ++round) {
    const entries = Array.from({ length: 40 }, make);
    const test = deoptimized => {
        warm(entries);
        deoptimize(deoptimized);
    };
    new Thread(test, entries.slice(20, 25)).join();
    test(entries.slice(30, 35));
    entries.fill(null);
    fullGC();
}
