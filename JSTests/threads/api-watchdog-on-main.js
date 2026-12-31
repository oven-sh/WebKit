//@ requireOptions("--useJSThreads=1", "--watchdog=200", "--watchdog-exception-ok")
load("./resources/harness.js", "caller relative");

const latch = new Latch;
new Thread(() => latch.wait());
new Thread(() => setTimeout(() => {}, 1e9));
for (;;) { }
