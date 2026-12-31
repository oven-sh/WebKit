//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false", "--zeroExecutableMemoryOnFree=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0")
load("./jit-ffi.js", "caller relative");
