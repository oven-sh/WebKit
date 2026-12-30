//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
load("./resources/harness.js", "caller relative");
load("./resources/import-constants.js", "caller relative");

// No code has folded a constant, so replacing one does not wait for a Thread that is stuck in native code.
const { overrideExportValue, waitWithoutStopping } = $vm, { load: read, store } = Atomics;
const isStuck = new Int32Array(new SharedArrayBuffer(4));
gc();
const thread = new Thread(() => waitWithoutStopping(isStuck));
while (!read(isStuck, 0)) { }
overrideExportValue(constants, "first", "new");
store(isStuck, 0, 0);
thread.join();
shouldBe(constants.first, "new");
