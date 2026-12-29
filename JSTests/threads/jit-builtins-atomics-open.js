//@ skip unless $hostOS == "linux"
//@ $skipModes.merge([:default, :no_jit_destroy_vm, :small_heap, :collect_continuously]) # They have no JIT, and so no owners.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=3", "--verifyGC=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Threads that count on one object do without its lock, until anything else takes that.
if (!$vm.ownsNewObjects()) {
    print("There are no owners where membarrier() is refused.");
    quit();
}

function count(object, counts) {
    Atomics.add(object, "first", 1);
    ++counts[0];
    Atomics.add(object, "second", 1);
    return currentTier();
}
noInline(count);

const make = () => ({ first: 0, second: 0, kept: null });
const changes = {
    freeze: object => Object.freeze(object).first,
    define: object => Object.defineProperty(object, "first", { writable: false }).first,
    restrict: object => Thread.restrict(object).first,
    store(object) {
        object.kept = [];
        object[0] = object.added = 1;
    },
    snapshot(object) {
        const [first, second] = Object.values(object);
        assert(first >= second && first <= second + 2, "that was no snapshot");
    },
    collect(object) {
        Atomics.store(object, "kept", [1, 2].slice());
        edenGC();
        shouldBe(object.kept.join(), "1,2");
    },
};

for (const [name, change] of Object.entries(changes)) {
    for (let round = 0; round < 3; ++round) {
        const object = make(), stop = new Int32Array(new SharedArrayBuffer(4));
        edenGC();
        const threads = [0, 1].map(() => new Thread(() => {
            const counts = new Int32Array(1);
            shouldReachTier(name, () => count(make(), counts));
            try {
                for (counts[0] = 0; !stop[0];)
                    count(object, counts);
            } catch (error) {
                assert(error instanceof (name === "restrict" ? ConcurrentAccessError : TypeError));
            }
            return counts[0];
        }));
        let last;
        try {
            for (let turn = 1, deadline = preciseTime() + 60; $vm.isUsedWithoutLock(object) !== "open"; ++turn) {
                assert(preciseTime() < deadline, "it was not opened");
                // On one core they do not meet each other at the lock. This sleeps with it.
                if (!(turn % 8))
                    $vm.lockAroundEngineLock([], object, { }, new Int32Array(new SharedArrayBuffer(4)));
                Atomics.wait(stop, 0, 0, 0.2);
            }
            last = change(object);
        } finally {
            stop[0] = 1;
        }
        const total = threads[0].join() + threads[1].join();
        shouldBe(last ?? object.first, total);
    }
}
