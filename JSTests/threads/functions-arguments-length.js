//@ skip unless $jitTests and supportsJSThreads? and $hostOS == "linux" and $architecture == "x86_64"
//@ slow!
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", *NO_CJIT_OPTIONS, *WARM_OPTIONS)
//@ run("dfg", "-e", "globalThis.requiredTier=2")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// One thread stores the length that is already there. Another reads it between two instructions of that store, and sees no other.
// The reader has to be optimized for an object whose length is a property by now. Any other waits for the lock.
const words = new Int32Array(new SharedArrayBuffer(8)), [countdown, request] = [0, 1], over = -1;
const box = { args: null, isStoring: false }, lengths = new Set;
let readers = 0, readsDuringStore = 0;
function startReader()
{
    const isWarm = new Latch, read = new Function("args", `lengths.add(args.length); return +currentTier(); // ${++readers}`);
    noInline(read);
    const thread = new Thread(() => {
        try {
            shouldReachTier("the reader", () => read(Object.assign(scoped(0, 1, 2, 3, 4, 5), { length: 6 })));
        } finally {
            isWarm.open();
        }
        while (!Atomics.load(words, request)) { }
        if (Atomics.exchange(words, request, 2) !== over && read(box.args) >= requiredTier && box.isStoring)
            ++readsDuringStore;
        Atomics.store(words, request, 0);
    });
    isWarm.wait();
    return thread;
}

function store(args, words)
{
    box.isStoring = true;
    $vm.meetBetweenInstructions(words, true);
    args.length = 6;
    box.isStoring = false;
    $vm.meetBetweenInstructions();
}
noDFG(store);
noInline(store);

function scoped(a, b) { (() => a + b); return arguments; }

// Returns how many instructions have run before the meeting, or before the stepping ended.
function storeWithMeetingAt(place)
{
    const reader = startReader();
    words[countdown] = place;
    store(box.args = scoped(0, 1, 2, 3, 4, 5), words);
    if (words[countdown])
        Atomics.store(words, request, over);
    reader.join();
    return place - words[countdown];
}

for (let i = 0; i < 1000; ++i)
    store(scoped(0, 1, 2, 3, 4, 5));
// A system call cuts the count short, and a slow path adds to it.
const instructions = Array.from({ length: 5 }, () => storeWithMeetingAt(1e6)).sort((a, b) => a - b)[2];
assert(instructions > 50, "the store was not stepped through");
for (let i = 0; i < 50 || readsDuringStore < 10; ++i) {
    assert(i < 2000, "the reader never meets the store");
    storeWithMeetingAt(Math.ceil(instructions * (i % 50 + 1) / 50));
}
shouldBe([...lengths].join(), "6");
