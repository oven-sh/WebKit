//@ requireOptions("--useJSThreads=1", "--watchdog=200", "--watchdog-exception-ok")

setTimeout(() => {}, 1e9);
new Thread(() => { for (;;) { } });
