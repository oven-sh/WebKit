//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// A Thread that is asleep when its code is ready installs it all the same. Until then the compilation keeps alive what the Thread has let go of.
const jobs = {
    // The code inlines the function.
    inlined(note) {
        const make = new Function("return () => tag`a`"), functions = [make(), make()];
        note(functions[0]());
        for (let i = 0; i < 3; i++) {
            callTwo(functions, 200);
            sleepSeconds(0.03);
        }
        for (let i = 0; i < 5; i++)
            callTwo(functions, 400);
    },
    // Baseline code for the function itself.
    own(note, size = 0) {
        const func = new Function("x", `for (let i = 0; i < 600; i++); if (x) { ${"x.a = x.b + x(x);".repeat(size)} } return (strings => strings)\`a\``);
        note(func());
    },
    // It cannot install the code while it defers collections, so it does that the next time it goes to sleep.
    deferred(note) {
        // So large that the compiler needs until then.
        jobs.own(note, 300);
        $vm.withCollectionsDeferred(() => {
            Atomics.add(state, "asleep", 1);
            Atomics.wait(state, "compiling", 1);
            Atomics.sub(state, "asleep", 1);
        });
    },
    // The same, but then it waits in its event loop.
    deferredInLoop(note) {
        jobs.deferred(note);
        return new Promise(resolve => setTimeout(resolve, 1000));
    },
};
globalThis.tag = strings => strings;
function callTwo(functions, count)
{
    let sum = 0;
    for (let i = 0; i < count; i++)
        sum += i > 1 ? 0 : functions[i]().length;
    return sum;
}

const state = { compiling: 1, asleep: 0, over: 0 }, targets = { }, names = Object.keys(jobs);
const threads = names.map(name => new Thread(async () => {
    const timer = jobs[name](target => targets[name] = target);
    Atomics.add(state, "asleep", 1);
    if (timer)
        await timer;
    else
        Atomics.wait(state, "over", 0);
}));
function letCompilersFinish(numberOfSleepers)
{
    while (Atomics.load(state, "asleep") < numberOfSleepers)
        sleepSeconds(0.001);
    for (let looks = 0; looks < 10;) {
        sleepSeconds(0.01);
        const { JIT } = $vm.helperThreadPoolStatistics();
        looks = JIT.running || JIT.demand ? 0 : looks + 1;
    }
}
letCompilersFinish(names.length);
Atomics.store(state, "compiling", 0);
Atomics.notify(state, "compiling");
letCompilersFinish(names.length);
const references = names.map(name => new WeakRef(targets[name]));
for (const name of names)
    targets[name] = null;
// Only one, because an idle Thread tidies up after a collection, which installs the code too.
releaseWeakRefs();
fullGC();
shouldBe(names.filter((name, index) => references[index].deref()).join(), "");
Atomics.store(state, "over", 1);
Atomics.notify(state, "over");
for (const thread of threads)
    thread.join();
