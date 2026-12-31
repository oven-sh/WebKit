//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/meetings.js", "caller relative");

const first = { }, second = { };
const make = (length, adjust = () => { }) => {
    const array = Reflect.construct(Array, [length]).fill(1);
    adjust(array);
    return Object.assign(array, { first, second });
};
noDFG(make);

// The named properties of an array do not move while another thread is between its test of the structure and its read.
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
