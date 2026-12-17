//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadStacksPerCarrier=1", "--jsThreadTimeSlice=200", "--scribbleFreeCells=1")
load("./resources/harness.js", "caller relative");

// Every Thread here shares one VM and one stack with the others.
const sleep = () => Atomics.wait({ x: 0 }, "x", 0, 1);
const joinChild = () => new Thread(() => { /(child)/.exec("child"); Promise.resolve().then(() => { }); }).join();
function spinUntilAnotherHasRun() {
    const flag = { isSet: false };
    new Thread(() => { /(other)/.exec("other"); flag.isSet = true; });
    while (!flag.isSet) { }
}

const local = new ThreadLocal;
for (const giveWay of [sleep, joinChild, spinUntilAnotherHasRun]) {
    const check = index => {
        const self = Thread.current;
        const restricted = Thread.restrict({ index });
        const weak = new WeakRef({ index });
        const log = [];
        local.value = index;
        /(\d+)/.exec("number " + index);
        Promise.resolve().then(() => log.push(Thread.current === self));
        giveWay();
        fullGC();
        shouldBe(Thread.current, self);
        shouldBe(local.value, index);
        shouldBe(RegExp.$1, String(index));
        shouldBe(restricted.index, index);
        shouldBe(weak.deref().index, index);
        shouldThrow(() => new Thread(() => restricted.index).join(), ConcurrentAccessError);
        log.push("end");
        return log;
    };
    for (const log of inParallel(4, check))
        shouldBe(log.join(), "end,true");
    // Below native frames.
    for (const log of inParallel(4, index => JSON.parse("0", () => check(index))))
        shouldBe(log.join(), "end,true");
}

// A Thread that is preempted keeps its lastIndex.
const shared = /a/g;
inParallel(4, index => {
    shared.lastIndex = index;
    for (const end = preciseTime() + 0.02; preciseTime() < end;)
        shouldBe(shared.lastIndex, index);
});

// A Thread that join() runs is not its joiner.
new Thread(function joiner() {
    assert(!new Thread(() => new Error().stack).join().includes("joiner"));
    const lock = new Lock;
    lock.hold(() => shouldThrow(() => new Thread(() => new Condition().wait(lock)).join(), TypeError));
}).join();

// Nor does it run out of its joiner's stack.
const chain = depth => depth ? new Thread(chain, depth - 1).join() + 1 : 0;
shouldBe(chain(20000), 20000);
const overflow = () => overflow() + 1;
inParallel(3, () => shouldThrow(overflow, RangeError));

// Only copied frames refer to these.
{
    const latches = [new Latch, new Latch, new Latch];
    const state = { waiting: 0 };
    const threads = Array.from({ length: 2000 }, (_, index) => new Thread(() => {
        for (const latch of latches) {
            const own = { list: [index] };
            Atomics.add(state, "waiting", 1);
            latch.wait();
            shouldBe(own.list[0], index);
        }
    }));
    latches.forEach((latch, round) => {
        while (Atomics.load(state, "waiting") < threads.length * (round + 1))
            sleep();
        for (const collect of round & 1 ? [edenGC, fullGC] : [edenGC, edenGC]) {
            collect();
            new Thread(() => Array.from({ length: 10000 }, () => ({ list: [-1] }))).join();
        }
        latch.open();
    });
    threads.forEach(thread => thread.join());
}

async function fib(n) {
    if (n < 2)
        return n;
    const self = Thread.current;
    const [a, b] = [new Thread(fib, n - 1), new Thread(fib, n - 2)];
    const sum = await a.asyncJoin() + await b.asyncJoin();
    shouldBe(Thread.current, self);
    return sum;
}
asyncTest(async () => shouldBe(await new Thread(fib, 16).asyncJoin(), 987));
