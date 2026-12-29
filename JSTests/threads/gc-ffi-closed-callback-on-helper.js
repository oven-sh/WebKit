//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false", "--zeroExecutableMemoryOnFree=1", "--useConcurrentJIT=0", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0")
load("./gc-ffi-closed-callback.js", "caller relative");
