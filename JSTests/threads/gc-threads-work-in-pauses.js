//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--gcMaxHeapSize=1000000", "--scribbleFreeCells=1", "--verifyGC=1", "--verifySoloMarking=1")
load("./resources/harness.js", "caller relative");

// Every collection here is started by an allocation, so a thread conducts it and the others visit their own roots.
const build = depth => depth ? { left: build(depth - 1), right: build(depth - 1) } : { left: null, right: null };
const size = tree => tree.left ? 1 + size(tree.left) + size(tree.right) : 1;

function allocate(rounds) {
    for (let i = 0; i < rounds; ++i)
        shouldBe(size(build(8)), 511);
}

{
    // Each link is found by the constraints of another thread than the one before, so each takes one more round.
    const count = 4;
    const links = 24;
    const shared = { key: { }, turn: 0 };
    const first = shared.key;
    const maps = inParallel(count, index => {
        const map = new WeakMap;
        for (let turn; (turn = Atomics.load(shared, "turn")) < links; allocate(1)) {
            if (turn % count !== index)
                continue;
            map.set(shared.key, shared.key = { turn, tree: build(3) });
            Atomics.add(shared, "turn", 1);
        }
        allocate(100);
        return map;
    });
    for (let turn = 0, key = first; turn < links; ++turn) {
        key = maps[turn % count].get(key);
        shouldBe(key.turn, turn);
        shouldBe(size(key.tree), 15);
    }
}

{
    // One thread has more to mark than fits in a pause, one does not allocate, and one keeps stopping the others.
    const shared = { busy: 3 };
    inParallel(4, index => {
        const held = build(index ? 4 : 15);
        if (index === 3) {
            while (Atomics.load(shared, "busy")) { }
        } else {
            for (let i = 0; i < 20; ++i) {
                allocate(10);
                if (index === 2)
                    $vm.withOtherThreadsStopped(() => { });
            }
            Atomics.sub(shared, "busy", 1);
        }
        shouldBe(size(held), index ? 31 : 65535);
    });
}

// At the end of the stack.
inParallel(3, () => {
    (function recurse() {
        try {
            recurse();
        } catch (error) {
            if (!(error instanceof RangeError))
                throw error;
            allocate(100);
        }
    })();
});
