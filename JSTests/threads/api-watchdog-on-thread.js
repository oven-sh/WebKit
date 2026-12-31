//@ requireOptions("--useJSThreads=1", "--watchdog=200", "--watchdog-exception-ok")
load("./resources/harness.js", "caller relative");

// The one thread that uses up its time ends the others, which are all blocked.
const latch = new Latch;
new Thread(() => latch.wait());
new Thread(() => setTimeout(() => {}, 1e9));
new Thread(() => { for (;;) { } });
latch.wait();
throw new Error("not terminated");
