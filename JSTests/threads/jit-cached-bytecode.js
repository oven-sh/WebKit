//@ if $jitTests and supportsJSThreads? then runBytecodeCacheNoAssertion("--useJSThreads=1", "--useJSThreadsJIT=1", "--diskCachePayloadIsPersistentForTesting=1", *EAGER_OPTIONS) else skip end
load("./functions-cached-bytecode.js", "caller relative");
