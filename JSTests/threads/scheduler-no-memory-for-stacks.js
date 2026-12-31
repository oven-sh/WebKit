//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadStacksBeforeFailure=6")
load("./resources/harness.js", "caller relative");

const directly = run => run();
const belowNativeFrames = run => JSON.parse("0", run);
const whenOpen = latch => Atomics.waitAsync(latch, "isOpen", false).value;
const nap = milliseconds => Atomics.wait({ x: 0 }, "x", 0, milliseconds);

// Starts Threads that block until one is refused. Returns a function that lets them go on and gives their results.
async function useUpStacks(call, goOn = index => index) {
    const latch = new Latch;
    const threads = [];
    for (;;) {
        assert(threads.length < 1000, "no Thread was refused");
        const index = threads.length;
        const started = new Latch;
        const joined = new Thread(() => call(() => {
            started.open();
            latch.wait();
            return goOn(index);
        })).asyncJoin();
        try {
            await Promise.race([whenOpen(started), joined]);
        } catch (error) {
            shouldBe(String(error), "RangeError: Thread could not be started");
            started.open();
            break;
        }
        threads.push(joined);
    }
    return async () => {
        latch.open();
        (await Promise.all(threads)).forEach(shouldBe);
        return threads.length;
    };
}

asyncTest(async () => {
    for (const call of [directly, belowNativeFrames]) {
        // An idle carrier gives pages back, so where those are what runs out, there are then more Threads than can have them.
        const takeTurns = index => {
            const own = [index];
            for (let i = 0; i < 4; i++)
                nap(1);
            return own[0];
        };
        const finishFirst = await useUpStacks(call, takeTurns);
        nap(150);
        const finishSecond = await useUpStacks(call, takeTurns);
        gc();
        const [first, second] = await Promise.all([finishFirst(), finishSecond()]);
        assert(first + second >= 5);

        // Between two turns a Thread has no stack.
        const mail = new Latch;
        const waiters = [];
        for (let index = 0; index < 20; index++) {
            const started = new Latch;
            waiters.push(new Thread(async () => (started.open(), await whenOpen(mail), index)).asyncJoin());
            started.wait();
        }
        const finish = await useUpStacks(call);
        mail.open();
        nap(30);
        gc();
        await finish();
        (await Promise.all(waiters)).forEach(shouldBe);

        // join() runs the function of a child on its own stack, and usually the rest of its turn on another.
        await (await useUpStacks(call, index => {
            const results = [];
            try {
                new Thread(async () => {
                    await null;
                    /(own)/.test("own");
                    nap(1);
                    gc();
                    if (index % 2)
                        await Atomics.waitAsync(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 1).value;
                    results.push(RegExp.$1);
                }).join();
            } catch (error) {
                // This Thread was preempted in front of join().
                shouldBe(String(error), "RangeError: Thread could not be started");
                return index;
            }
            shouldBe(results.join(), "own");
            return index;
        }))();
    }
    shouldBe(new Thread(() => "started").join(), "started");
});
