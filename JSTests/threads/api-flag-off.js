//@ requireOptions("--useJSThreads=0")
load("./resources/harness.js", "caller relative");

for (const name of ["Thread", "Lock", "Condition", "ThreadLocal", "ConcurrentAccessError"])
    assert(!(name in globalThis), name);

for (const name of ["load", "store", "add", "sub", "and", "or", "xor", "exchange", "compareExchange", "wait", "waitAsync", "notify"])
    shouldThrow(() => Atomics[name]({ key: 1 }, "key", 0, 0), TypeError);
