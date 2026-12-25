//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=2", "--jsThreadSpareCarriers=0")
load("./resources/harness.js", "caller relative");
load("./resources/wasm-modules.js", "caller relative");

const module = new WebAssembly.Module(wasmBytes.own);
const instantiate = (callback = x => x) => new WebAssembly.Instance(module, { env: { callback } }).exports;

// Each Thread keeps calling a function of the other VM, which keeps changing stacks.
const count = 48;
const end = Date.now() + 1000;
const gate = { arrived: 0, round: 0, lastRound: Infinity };
function meet()
{
    const round = Atomics.load(gate, "round");
    if (Atomics.add(gate, "arrived", 1) % count === count - 1) {
        if (Date.now() > end)
            gate.lastRound = Math.min(gate.lastRound, round + 1);
        Atomics.add(gate, "round", 1);
        Atomics.notify(gate, "round");
    }
    while (Atomics.load(gate, "round") === round)
        Atomics.wait(gate, "round", round);
    return round < gate.lastRound;
}

Error.stackTraceLimit = 0;
const functions = Array(count).fill(null);
const threads = functions.map((_, i) => new Thread(() => {
    functions[i] = instantiate().answer;
    meet();
    const makeCaller = name => new Function("f", `try { f(); return 1; } catch { return 0; } // ${name}`);
    const [probe, call] = [makeCaller("probe"), makeCaller(i)];
    const foreign = [...functions.slice(i), ...functions].find(f => !probe(f)) ?? null;
    let allowed = 0;
    while (meet())
        allowed += call(foreign) + call(foreign);
    return allowed;
}));
for (const thread of threads)
    shouldBe(thread.join(), 0);
