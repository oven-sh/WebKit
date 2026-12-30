//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/meetings.js", "caller relative");

const first = { }, second = { };
const make = (length, adjust = () => { }) => {
    const array = Reflect.construct(Array, [length]).fill(1);
    adjust(array);
    return Object.assign(array, { first, second });
};
noDFG(make);
const butterflyOf = array => BigInt(describe(array).match(/butterfly (0x[0-9a-f]+)/i)[1]);

// An array with named properties comes to move its header in place of its elements, beside a busy thread and a blocked one.
const state = { queues: [], isOver: 0 };
const others = [() => Atomics.wait(state, "isOver", 0), () => {
    while (!Atomics.load(state, "isOver")) {
        for (const queue of state.queues)
            assert(queue.first === first && queue.second === second, "a name has another value");
    }
}].map(func => new Thread(func));
try {
    for (const adjust of [undefined, ensureArrayStorage]) {
        const queues = state.queues = [make(1 << 16, adjust), make(1 << 16, adjust)];
        const movesHeader = queue => {
            const before = butterflyOf(queue), item = queue.shift(), after = butterflyOf(queue);
            queue.unshift(item);
            return after === before + 8n && butterflyOf(queue) === before;
        };
        for (let inARow = 0, deadline = preciseTime() + 30; inARow < 200; inARow = queues.map(movesHeader).includes(false) ? 0 : inARow + 1)
            assert(preciseTime() < deadline, "the elements still move");
    }
} finally {
    Atomics.store(state, "isOver", 1);
    Atomics.notify(state, "isOver");
    others.forEach(thread => thread.join());
}

// Not while another thread is between its test of the structure and its read.
const giveStartOffset = array => array.shift();
for (const adjust of [giveStartOffset, ensureArrayStorage]) {
    atEachNode(`a name of a queue behind ${adjust.name}`, {
        make: willChange => [make(willChange ? 1 << 18 : 200, adjust)],
        use(a) { return a.first; },
        change(a) {
            for (let i = 0; i < 40; ++i)
                Array.prototype.shift.call(a);
        },
        check: result => result === first,
    });
}

// Nor if a watchpoint stands for the test.
var constantQueue, readConstant;
atEachNode("a name of a constant queue", {
    prepare(place) {
        constantQueue = make(1 << 18, giveStartOffset);
        // It has a structure of its own, and a value that cannot be folded.
        constantQueue["name" + place] = 0;
        readConstant = new Function("queue", `return () => queue.first; // ${place}`)(constantQueue);
        for (let i = 0; i < 200; ++i)
            constantQueue.first = (readConstant(), i & 1 ? first : second);
    },
    make: () => [readConstant],
    use(read) { return read(); },
    change() {
        for (let i = 0; i < 40; ++i)
            Array.prototype.shift.call(constantQueue);
    },
    check: result => result === first,
});

// An array can die while the other threads have yet to poll.
for (let i = 0; i < 4; ++i) {
    make(1 << 20).shift();
    fullGC();
}
