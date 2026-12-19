//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const count = 300;
const finish = new Latch;
const state = { started: 0 };
const threads = Array.from({ length: count }, (_, i) => new Thread(() => {
    const onlyOnStack = { text: "thread " + i };
    if (Atomics.add(state, "started", 1) === count - 1)
        Atomics.notify(state, "started");
    finish.wait();
    return onlyOnStack;
}));
for (let started; (started = Atomics.load(state, "started")) < count;)
    Atomics.wait(state, "started", started);

for (let i = 0; i < 3; ++i) {
    edenGC();
    edenGC();
    fullGC();
}
finish.open();
threads.forEach((thread, i) => shouldBe(thread.join().text, "thread " + i));
