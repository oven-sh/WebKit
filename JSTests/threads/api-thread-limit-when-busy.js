//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--maxJSThreads=2", "--jsThreadCarriers=2")
load("./resources/harness.js", "caller relative");

// Below the limit, Threads that spin would get spare VMs. At the limit they take turns.
const state = { spinning: 0, sleeping: 0 };
Array.from({ length: 6 }, () => new Thread(() => {
    Atomics.add(state, "spinning", 1);
    while (Atomics.load(state, "spinning") < 6) { }
})).forEach(thread => thread.join());
shouldBe($vm.numberOfThreadVMs(), 2);

// With every VM blocked in native code a new Thread waits, also beyond the two seconds after which a lack of memory would fail it.
const sleepers = [0, 1].map(() => new Thread(() => {
    Atomics.add(state, "sleeping", 1);
    Atomics.notify(state, "sleeping");
    sleepSeconds(2.5);
}));
for (let count; (count = Atomics.load(state, "sleeping")) < 2;)
    Atomics.wait(state, "sleeping", count);
shouldBe(new Thread(() => 42).join(), 42);
sleepers.forEach(thread => thread.join());
shouldBe($vm.numberOfThreadVMs(), 2);
