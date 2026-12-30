//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useJSThreadInlineJoin=0", "--validateDoesGC=0")
//@ 8.times { |i| run("destroy-vm-#{i}", "--destroy-vm") }

// The plans of a Thread go on folding a module's constant while the root VM is being destroyed.
let functions;
import("./resources/many-plans.mjs").then(namespace => { functions = namespace.functions; });
drainMicrotasks();

new Thread(() => {
    for (let i = 0; !numberOfDFGCompiles(functions[0]); ++i) {
        for (const func of functions)
            func(i);
    }
}).join();
