//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A loop that resolves a long rope in each turn lets another thread stop it before the 1024 turns of a strip are over.
new Thread(() => new Uint8Array(8).buffer.transfer()).join();
const longText = "a".repeat(1 << 20), turn = new Int32Array(1);
var tier, sink;

for (const read of ["text.charCodeAt(i)", "text.charAt(i).length", "text[i].length", "text.codePointAt(i)", "text.at(i).length"]) {
    const run = new Function("text", "view", `tier = currentTier(); let i = 0; for (; i < view.length; turn[0] = ++i) { text += "x"; sink = ${read}; } return i;`);
    noInline(run);
    const isStopped = () => {
        shouldReachTier(read, () => (run("abc", new Uint8Array(8)), tier));
        const buffer = new ArrayBuffer(1000);
        turn[0] = 0;
        const view = new Uint8Array(buffer), stopper = new Thread(() => {
            while (!Atomics.load(turn, 0)) { }
            buffer.transfer();
        });
        const turns = run(longText, view);
        stopper.join();
        return turns < 1000;
    };
    // The other thread may get no processor for a while.
    assert(Array.from({ length: 20 }).some(isStopped), `${read} is never stopped`);
}
