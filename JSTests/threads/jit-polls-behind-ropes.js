//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A loop that resolves a long rope in each turn, or goes through another large value, lets another thread stop it before the 1024 turns of a strip are over.
new Thread(() => new Uint8Array(8).buffer.transfer()).join();
const longText = "a".repeat(1 << 20), turn = new Int32Array(1);
var tier, sink;

function test(body, small, large)
{
    const run = new Function("x", "view", "end", `tier = currentTier(); let i = 0; for (; view.length && i !== end; turn[0] = ++i) { ${body}; } return i;`);
    noInline(run);
    const isStopped = () => {
        shouldReachTier(body, () => (run(small, new Uint8Array(8), 8), tier));
        const buffer = new ArrayBuffer(8);
        turn[0] = 0;
        const view = new Uint8Array(buffer), stopper = new Thread(() => {
            while (Atomics.load(turn, 0) < 8) { }
            buffer.transfer();
        });
        const turns = run(large, view, -1);
        stopper.join();
        return turns % 1024 > 1;
    };
    // The stop may come at the end of a strip by chance.
    assert(Array.from({ length: 5 }).some(isStopped), `${body} is only stopped at the end of a strip`);
}

for (const read of ["x.charCodeAt(i)", "x.charAt(i).length", "x[i].length", "x.codePointAt(i)", "x.at(i).length"])
    test(`x += "x"; sink = ${read}`, "abc", longText);

const twoBigInts = bits => [1n << bits, 1n << bits], twoNames = text => Object.keys({ [text + 1]: 0, [text + 2]: 0 }), map = new Map([[1n, 1]]);
for (const expression of ["x[0] < x[1]", "x[0] === x[1]", "map.get(x[0])"])
    test(`sink = ${expression}`, twoBigInts(70n), twoBigInts(1000000n));
test("sink = x[0] <= x[1]", twoNames("abc"), twoNames(longText));
