//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--contendedWritesToStripeMap=2", "--pauseFactorAfterSettlingMap=0")
load("./resources/harness.js", "caller relative");

const { isStriped } = $vm;
const make = () => new Map(Array.from({ length: 64 }, (_, i) => [i, i]));
const write = (map, key) => map.set(key, 0).delete(key);
function beside(count, other, own) {
    const state = { started: 0, stop: 0 };
    const threads = Array.from({ length: count }, () => new Thread(() => {
        for (Atomics.add(state, "started", 1); !Atomics.load(state, "stop");)
            other();
    }));
    try {
        while (Atomics.load(state, "started") < count)
            sleepSeconds(0.001);
        own();
    } finally {
        Atomics.store(state, "stop", 1);
        threads.forEach(thread => thread.join());
    }
}

// Readers are no reason to stripe.
{
    const map = make();
    beside(2, () => (shouldBe(map.get(5), 5), assert(map.size >= 64)), () => {
        for (const end = preciseTime() + 0.5; preciseTime() < end;) {
            write(map, -1);
            assert(!isStriped(map), "one writer has striped it");
        }
    });
}

// A second writer is, for as long as it writes. On one core they may never meet.
if (jscOptions().useJSThreadsJIT && jscOptions().useJIT) {
    const map = make(), other = { writes: 0 };
    const use = afterRound => {
        for (let round = 0; round < 50; ++round) {
            for (let i = 0; i < 10000; ++i)
                shouldBe(map.get(i & 63), i & 63);
            afterRound();
            write(map, -1);
        }
    };
    beside(1, () => (write(map, -2), Atomics.add(other, "writes", 1)), () => {
        for (const end = preciseTime() + 5; !isStriped(map) && preciseTime() < end;)
            write(map, -1);
        if (!isStriped(map))
            return;
        use(() => {
            for (const before = Atomics.load(other, "writes"); Atomics.load(other, "writes") < before + 2;)
                sleepSeconds(0.0001);
            assert(isStriped(map), "it has been settled beside two writers");
        });
    });
    use(() => { });
    assert(!isStriped(map), "one writer keeps it striped");
}
