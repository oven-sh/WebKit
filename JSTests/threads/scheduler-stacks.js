//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0")
load("./resources/harness.js", "caller relative");

// More Threads are parked than a carrier keeps stacks for. Each has to get its frames back, and all the room below them.
const count = 400;
const manyArguments = Array(20000).fill(0);
const overflow = () => overflow() + 1;
const below = (depth, run) => depth ? below(depth - 1, run) + depth : run();

function barrier() {
    const latch = new Latch;
    const state = { left: count };
    return () => Atomics.sub(state, "left", 1) === 1 ? latch.open() : latch.wait();
}

const directly = run => run();
const belowNativeFrames = run => JSON.parse("0", run);
for (const call of [directly, belowNativeFrames]) {
    const barriers = [barrier(), barrier()];
    inParallel(count, index => {
        const sum = call(() => below(index, () => {
            const own = { list: [index] };
            for (const meet of barriers) {
                meet();
                // This frame skips pages.
                if (!(index % 8))
                    shouldBe(Math.max.apply(null, manyArguments), 0);
                if (index % 200 === 199) {
                    shouldThrow(overflow, RangeError);
                    shouldThrow(() => JSON.stringify({ toJSON: function deeper() { return JSON.stringify({ toJSON: deeper }); } }), RangeError);
                    fullGC();
                }
            }
            return own.list[0];
        }));
        shouldBe(sum, index + index * (index + 1) / 2);
    });
}
