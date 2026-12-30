//@ slow!
//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadTimeSlice=10000", "--jsThreadsKeptApart=512", "--jsThreadsAnswerRequests=1")
//@ run("kept-apart")
globalThis.answersRequests = true;
load("./jit-backlog.js", "caller relative");
