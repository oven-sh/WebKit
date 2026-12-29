//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// shift() soon moves the start of a long array and not its elements, also beside a thread that reads a named property.
const queue = Object.assign(Array.from({ length: 2000 }, (_, i) => i), { name: "jobs", isOver: false });
const hasStarted = new Latch;
function read(queue, turns) {
    for (let i = 0; i < turns && !queue.isOver; ++i)
        shouldBe(queue.name, "jobs");
    return currentTier();
}
noInline(read);
const reader = new Thread(() => {
    try {
        shouldReachTier("the reader", () => read(queue, 2));
    } finally {
        hasStarted.open();
    }
    while (!queue.isOver)
        read(queue, 1e9);
});
hasStarted.wait();

const butterfly = () => BigInt(/with butterfly (?:0x)?([0-9a-f]+)/i.exec(describe(queue))[1].replace(/^/, "0x"));
try {
    for (let moves = 0, turn = 0, deadline = preciseTime() + 30; moves < 100; ++turn) {
        assert(preciseTime() < deadline, "the start does not move");
        const before = butterfly();
        shouldBe(queue.shift(), turn % 2000);
        moves += butterfly() === before + 8n;
        queue.push(turn % 2000);
    }
} finally {
    queue.isOver = true;
}
reader.join();
