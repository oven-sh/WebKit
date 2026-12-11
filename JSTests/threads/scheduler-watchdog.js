//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--watchdog=200", "--watchdog-exception-ok")
load("./resources/harness.js", "caller relative");

// A Thread that ends does not stop the watchdog for the others of its VM.
const [hasStarted, hasEnded] = [new Latch, new Latch];
new Thread(() => {
    hasStarted.open();
    hasEnded.wait();
    for (;;) { }
});
hasStarted.wait();
new Thread(() => { }).join();
hasEnded.open();
new Latch().wait();
throw new Error("not terminated");
