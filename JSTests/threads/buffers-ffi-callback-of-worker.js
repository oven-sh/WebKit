//@ slow!
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false", "--validateExceptionChecks=0")
load("./resources/harness.js", "caller relative");

// A call of this group runs a callback of an idle Worker, which ends while the call goes on. So a transfer here must not look at the result.
// No caller in the Worker's VM checks for an exception of the callback, so that cannot be validated.
async function test() {
    // The native function's flag, and what it reads.
    const words = new Uint32Array(new SharedArrayBuffer(8)).fill(42, 1);
    const worker = new Worker(`onmessage = ({ data: words }) => {
        globalThis.freedWithHeap = $vm.createCountedBuffer();
        postMessage($vm.ffiCallback({ args: [], returns: "ptr" }, () => words.subarray(1)).ptr);
        (function poll() {
            if (!Atomics.load(words, 0))
                return setTimeout(poll, 10);
            close();
        })();
    }`, { source: "string" });
    const { data: callback } = await new Promise(resolve => (worker.onmessage = resolve, worker.postMessage(words)));
    const thread = new Thread(() => {
        try {
            while ($vm.numberOfCountedBuffers()) { }
            // These reuse the Worker's blocks.
            const objects = [];
            for (let i = 0; i < 40; ++i) {
                for (let j = 0; j < 5000; ++j)
                    objects.push({ j }, [j + 0.5]);
                new ArrayBuffer(8).transfer();
            }
        } finally {
            Atomics.store(words, 0, 2);
        }
    });
    shouldBe($vm.ffiFunction({ args: ["function", "ptr"], returns: "u32" }, $vm.ffiFixture("ffi_call_cb_then_wait"), "call")(callback, words), 42);
    thread.join();
}

if ($vm.useJIT())
    asyncTest(test);
