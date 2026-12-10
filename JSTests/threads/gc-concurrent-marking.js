//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useConcurrentGC=1", "--scribbleFreeCells=1")
load("./resources/harness.js", "caller relative");

// Threads run while the collector marks, and move what it has not seen yet into what it has.
const nodes = inParallel(3, () => Array.from({ length: 30000 }, (_, i) => ({ value: { i } }))).flat();
const state = { movers: 3 };
const deadline = preciseTime() + 60;

const inHand = inParallel(4, index => {
    let value = { i: 0 };
    if (!index) {
        while (Atomics.load(state, "movers") && preciseTime() < deadline)
            fullGC();
        return value;
    }
    for (let i = index, movedWhileMarking = 0; movedWhileMarking < 20000; i = (i + 7919) % nodes.length) {
        assert(preciseTime() < deadline, "the thread did not run during marking");
        value = Atomics.exchange(nodes[i], "value", value);
        movedWhileMarking += $vm.isMarking();
    }
    Atomics.sub(state, "movers", 1);
    return value;
});

gc();
shouldBe([...inHand, ...nodes.map(node => node.value)].reduce((sum, value) => sum + value.i, 0), 3 * 30000 * 29999 / 2);
