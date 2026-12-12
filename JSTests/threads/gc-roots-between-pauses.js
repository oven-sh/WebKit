//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useConcurrentGC=1", "--scribbleFreeCells=1")
load("./resources/harness.js", "caller relative");

// While the collector marks, a thread that allocates hands it the cells on its own stack.
const build = (label, depth) => ({ label, left: depth ? build(label, depth - 1) : null, right: depth ? build(label, depth - 1) : null });
const isIntact = (tree, label) => tree.label === label && (!tree.left || (isIntact(tree.left, label) && isIntact(tree.right, label)));

// That makes every collection outlast its first pause.
let chain = null;
for (let i = 0; i < 100000; ++i)
    chain = { next: chain };

function whileCollecting(step)
{
    const state = { isDone: false, stepsWhileMarking: 0 };
    const deadline = preciseTime() + 60;
    inParallel(4, index => {
        try {
            if (index) {
                while (!Atomics.load(state, "isDone")) {
                    step();
                    Atomics.add(state, "stepsWhileMarking", +$vm.isMarking());
                }
                return;
            }
            for (let i = 0; (i < 20 || Atomics.load(state, "stepsWhileMarking") < 20) && !Atomics.load(state, "isDone"); ++i) {
                assert(preciseTime() < deadline, "the threads did not run during marking");
                fullGC();
            }
        } finally {
            Atomics.store(state, "isDone", true);
        }
    });
}

// It leaves those of other heaps to the last pause.
const slots = Array.from({ length: 64 }, (_, label) => ({ tree: build(label, 2) }));
whileCollecting(function hold(label = 0) {
    if (label === slots.length)
        return;
    const tree = Atomics.exchange(slots[label], "tree", build(label, 2));
    hold(label + 1);
    assert(isIntact(tree, label), "a cell on a stack was freed");
});

// Frames of WebAssembly hold any bits. These point at cells that are free, and into the block that is being allocated from.
if (typeof WebAssembly === "object") {
    // (func (export "f") (param f64) (result f64) (call $m.f) (local.get 0))
    const module = new WebAssembly.Module(new Uint8Array([
        0, 97, 115, 109, 1, 0, 0, 0, 1, 9, 2, 96, 0, 0, 96, 1, 124, 1, 124, 2, 7, 1, 1, 109, 1, 102, 0, 0,
        3, 2, 1, 1, 7, 5, 1, 1, 102, 0, 1, 10, 8, 1, 6, 0, 16, 0, 32, 0, 11,
    ]));
    const steps = new ThreadLocal();
    whileCollecting(() => {
        if (!steps.value) {
            const addresses = new Float64Array(64);
            let count = 0;
            let depth = 0;
            function descend() {
                if (depth < addresses.length)
                    return void keepInFrame(addresses[depth++]);
                for (let i = 0; i < 20; ++i)
                    assert(isIntact(build(i, 5), i));
            }
            const keepInFrame = new WebAssembly.Instance(module, { m: { f: descend } }).exports.f;
            steps.value = () => {
                addresses[count % addresses.length] = addressOf(count % 2 ? build(0, 0) : () => count) + (count++ % 61) * 96 * Number.MIN_VALUE;
                depth = 0;
                descend();
            };
        }
        steps.value();
    });
}
