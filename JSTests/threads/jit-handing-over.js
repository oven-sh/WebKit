//@ skip unless $hostOS == "linux"
//@ $skipModes.merge([:default, :no_jit_destroy_vm, :small_heap, :collect_continuously]) # They have no JIT, and so no owners.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// A thread whose objects are taken in batches does not go on locking its own in between.
const write = optimized("array, count", "for (let i = 0; i < count; ++i) { array.push(i); array.pop(); } return array;", func => func(filled(1, 1), 10));
if (!$vm.ownsNewObjects()) {
    print("There are no owners where membarrier() is refused.");
    quit();
}

const box = { array: null };
const consumer = new Thread(() => {
    for (let array; (array = Atomics.load(box, "array")) !== "done";) {
        array?.forEach(each => each.pop());
        Atomics.compareExchange(box, "array", array, null);
    }
});

const deadline = preciseTime() + 60;
const checkDeadline = what => assert(preciseTime() < deadline, what);
// It takes at least this long to pay for the fences by waiting.
const shortestWait = 0.01;
try {
    for (let wasEarly = false; !wasEarly;) {
        sleepSeconds(shortestWait);
        let beforeLastTake = 0;
        while ($vm.ownsNewObjects()) {
            beforeLastTake = preciseTime();
            Atomics.store(box, "array", Array.from({ length: 200 }, () => write([0].slice(), 1)));
            do
                checkDeadline("the consumer does not make it lock");
            while (Atomics.load(box, "array"));
        }
        while (!$vm.ownsNewObjects()) {
            write(filled(1, 1), 100);
            checkDeadline("it always waits");
        }
        wasEarly = preciseTime() - beforeLastTake < shortestWait;
    }
} finally {
    Atomics.store(box, "array", "done");
    consumer.join();
}
