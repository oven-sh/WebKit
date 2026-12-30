//@ slow!
//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--jsThreadCarriers=1", "--jsThreadTimeSlice=6000", "--jsThreadsAnswerRequests=0")
//@ run("kept-apart", "--jsThreadsKeptApart=512")
//@ run("sharing", "--jsThreadsKeptApart=0")
load("./resources/harness.js", "caller relative");

// The first Thread keeps calling functions that are new to its VM until another has started.
const functions = Array.from({ length: 10000 }, (_, i) => new Function(`return ${i}`));
functions.forEach(func => func());
const state = { started: 0 };

function work()
{
    Atomics.add(state, "started", 1);
    for (let i = 0; Atomics.load(state, "started") < 2; ++i) {
        assert(i < functions.length, "no other Thread starts");
        functions[i]();
        for (const end = preciseTime() + 0.001; i > 100 && preciseTime() < end;) { }
    }
}

asyncTest(() => Promise.all(Array.from({ length: 4 }, () => new Thread(work).asyncJoin())));
