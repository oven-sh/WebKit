//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--watchdog=200", "--watchdog-exception-ok")
load("./resources/harness.js", "caller relative");

// Threads that come and go do not give more time to another of their VM.
const never = { value: 0 };
const state = { turns: 0 };
const hasStarted = new Latch;
new Thread(() => {
    hasStarted.open();
    for (;;) {
        for (const end = preciseTime() + 0.01; preciseTime() < end;);
        Atomics.wait(never, "value", 0, 1);
        state.turns++;
    }
});
hasStarted.wait();
while (state.turns < 1000) {
    try {
        new Thread(() => { }).asyncJoin().catch(() => { });
    } catch (error) {
        // The termination has begun.
        assert(error instanceof RangeError, error);
    }
    Atomics.wait(never, "value", 0, 100);
}
throw new Error("not terminated");
