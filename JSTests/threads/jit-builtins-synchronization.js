//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// hold() excludes and orders, also when its callback throws or waits.
{
    const lock = new Lock, inner = new Lock, condition = new Condition;
    const object = { count: 0 }, array = [0], counts = [0, 0, 0];
    let variable = 0;
    const step = (i, thread) => {
        const optimized = currentTier() >= requiredTier;
        const stale = variable + object.count + array[0];
        try {
            const result = lock.hold(() => {
                assert(variable === object.count && variable === array[0] && stale <= 3 * variable);
                inner.hold(() => ++variable);
                ++object.count;
                ++array[0];
                if (!(i % 5000))
                    throw thread;
                return i;
            });
            shouldBe(result, i);
        } catch (error) {
            shouldBe(error, thread);
        }
        ++counts[thread];
        return optimized;
    };
    raceOptimized(30000, step, step, step);
    shouldBe(variable, counts[0] + counts[1] + counts[2]);

    let turn = 0;
    const pass = from => lock.hold(() => {
        while (turn === 1 - from)
            condition.wait(lock);
        if (turn === from)
            turn = 1 - from;
        condition.notify();
        return currentTier() >= requiredTier;
    });
    const partner = new Thread(() => {
        while (turn >= 0)
            pass(1);
    });
    raceOptimized(500, () => pass(0));
    lock.hold(() => {
        turn = -1;
        condition.notify();
    });
    partner.join();
}

{
    const lock = new Lock;
    const hold = (receiver, callback) => Lock.prototype.hold.call(receiver, callback) || currentTier() >= requiredTier;
    noInline(hold);
    const nothing = () => { };
    raceOptimized(10, () => hold(lock, nothing));
    shouldBe(shouldThrow(() => hold(lock, () => hold(lock, nothing)), Error).message, "Lock is not recursive");
    shouldThrow(() => hold({ }, nothing), TypeError);
    shouldThrow(() => hold(lock, { }), TypeError);
    shouldBe(hold(lock, new Proxy(() => 1, { })), 1);
    const recurse = () => new Lock().hold(recurse);
    shouldThrow(() => hold(lock, recurse), RangeError);
    new Thread(() => hold(lock, nothing)).join();
    shouldBe(Lock.prototype.hold.name + Lock.prototype.hold.length, "hold1");
}

// A lock hands over the lastIndex of a RegExp.
{
    const lock = new Lock, regExp = /a/g;
    let count = 0;
    const step = () => {
        lock.hold(() => shouldBe(regExp.lastIndex++, count++));
        return currentTier() >= requiredTier;
    };
    raceOptimized(5000, step, step, step);
}

// A termination runs no catch block, and still lets go of the locks that it has come through.
{
    const outer = new Lock, first = new Lock, second = new Lock;
    const step = spins => first.hold(() => second.hold(() => {
        while (spins-- > 0);
        return currentTier() >= requiredTier;
    }));
    noInline(step);
    raceOptimized(10, () => step(2.5));
    outer.hold(() => {
        shouldThrow(() => $vm.callWithTimeLimit(() => step(Infinity), 20), RangeError);
        shouldThrow(() => outer.hold(() => { }), Error);
    });
    new Thread(() => outer.hold(() => step(0))).join();
}

// More ThreadLocals than the table of recent ones has room for, with values that only they keep alive.
for (const length of [2, 100]) {
    const locals = Array.from({ length }, () => new ThreadLocal);
    const step = (i, thread) => {
        for (const local of locals) {
            if (i)
                shouldBe(local.value.id, 4 * (i - 1) + thread);
            local.value = thread;
            local.value = { id: 4 * i + local.value };
        }
        if (!(i & 255))
            edenGC();
        return currentTier() >= requiredTier;
    };
    raceOptimized(2000, step, step, step);
}
