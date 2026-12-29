//@ slow!
//@ skip unless $hostOS == "linux" and $architecture == "x86_64"
//@ $skipModes.merge([:default, :no_jit_destroy_vm, :small_heap, :collect_continuously]) # They have no JIT code to step through.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// A read never gives an element that is not in the array yet, wherever a pop() and the first half of a push() come in between.
const words = new Int32Array(new SharedArrayBuffer(16));
const countdown = 0, request = 1, mayFinish = 2, hasFinished = 3, appended = 99;
let array;
const changer = new Thread(() => {
    for (let state; (state = Atomics.compareExchange(words, request, 1, 2)) !== 3;) {
        if (state !== 1)
            continue;
        array.pop();
        $vm.appendSlowly(array, appended, words);
        Atomics.store(words, hasFinished, 1);
    }
});

function test(value, others) {
    const results = new Set;
    // A system call ends the stepping too.
    for (let place = 1, misses = 0, read; misses < 5;) {
        // Its exits would make it another kind of read.
        if (!read || reoptimizationRetryCount(read))
            read = optimized("a, i", "return a[i];", (func, turn) => turn % 2 ? func(filled(3, value), 2) : func(...others));
        array = filled(3, value);
        words[mayFinish] = words[hasFinished] = 0;
        words[countdown] = place;
        $vm.meetBetweenInstructions(words);
        const result = read(array, 2);
        $vm.meetBetweenInstructions();
        const hasMet = !words[countdown];
        const mayBeInArray = Atomics.exchange(words, mayFinish, 1);
        while (hasMet && !Atomics.load(words, hasFinished)) { }
        assert(result === value || result === undefined || (result === appended && mayBeInArray), `${result} in place of ${value}, beside ${others}, at instruction ${place}`);
        misses = hasMet ? 0 : misses + 1;
        if (hasMet) {
            results.add(result === value);
            ++place;
        }
    }
    assert(results.size === 2, "the meetings were not on both sides of the load");
}
noDFG(test);

try {
    for (const value of [1, 1.5, "a"]) {
        test(value, [filled(3, value), 0]);
        test(value, [filled(3, value), 5]);
    }
    test(1, [new Int32Array(1), 0]);
} finally {
    Atomics.store(words, request, 3);
    changer.join();
}
