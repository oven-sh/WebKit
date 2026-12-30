//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--forceDebuggerBytecodeGeneration=1", "--alwaysUseShadowChicken=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A collection reads the scope from each frame of a thread that has stopped at a poll. These functions have no other variable.
const functions = $vm.createBuiltin(`(function () {
    "use strict";
    function plain(tier) { return +tier(); }
    function callsAnother(tier) { return plain(tier) >= 0 && +tier(); }
    function callsItself(tier, turns) { return turns ? callsItself(tier, turns - 1) : +tier(); }
    function loops(tier, turns) { while (turns--) { } return +tier(); }
    function catches(tier) { try { throw tier; } catch { } return +tier(); }
    return [plain, callsAnother, callsItself, loops, catches];
})`)();

const numbers = new Array(64).fill(1.5);
function callOverNumbers(func) {
    Math.max.apply(null, numbers);
    return func(currentTier, 2);
}
noInline(callOverNumbers);
noDFG(callOverNumbers);

for (const func of functions) {
    shouldReachTier(func.name, () => callOverNumbers(func));

    const state = { calls: 0, done: false };
    const collector = new Thread(() => {
        for (let i = 0; i < 40; ++i) {
            for (const calls = Atomics.load(state, "calls"); Atomics.load(state, "calls") < calls + 2;) { }
            edenGC();
        }
        Atomics.store(state, "done", true);
    });
    while (!Atomics.load(state, "done")) {
        for (let i = 0; i < 10; ++i)
            callOverNumbers(func);
        Atomics.add(state, "calls", 1);
    }
    collector.join();
}
