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
    own(note) {
        const func = new Function("for (let i = 0; i < 600; i++); return (strings => strings)`a`");
        note(func());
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

const state = { asleep: 0, over: 0 }, targets = { }, names = Object.keys(jobs);
const threads = names.map(name => new Thread(() => {
    jobs[name](target => targets[name] = target);
    Atomics.add(state, "asleep", 1);
    Atomics.wait(state, "over", 0);
}));
while (Atomics.load(state, "asleep") < names.length)
    sleepSeconds(0.001);
const references = names.map(name => new WeakRef(targets[name]));
for (const name of names)
    targets[name] = null;
const isCompiling = () => { const { JIT } = $vm.helperThreadPoolStatistics(); return JIT.running || JIT.demand; };
for (let looks = 0; looks < 30; looks = isCompiling() ? 0 : looks + 1)
    sleepSeconds(0.01);
// Only one, because an idle Thread tidies up after a collection, which installs the code too.
releaseWeakRefs();
fullGC();
shouldBe(names.filter((name, index) => references[index].deref()).join(), "");
Atomics.store(state, "over", 1);
Atomics.notify(state, "over");
for (const thread of threads)
    thread.join();
