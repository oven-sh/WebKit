//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Sleepers are woken one at a time, each by the one before. A link that is missing is a hang.
const count = 12;
for (const notifiesUnderLock of [true, false]) {
    const lock = new Lock, allArrived = new Condition;
    let arrived = 0, turn = 0;
    inParallel(count, () => {
        for (let round = 0; round < 200; round++) {
            const isLast = lock.hold(() => {
                if (++arrived % count) {
                    while (turn === round)
                        allArrived.wait(lock);
                    return false;
                }
                turn++;
                if (notifiesUnderLock) {
                    shouldBe(allArrived.notifyAll(), count - 1);
                    shouldBe(allArrived.notify(), 0);
                }
                // Long enough for the lock to be handed over.
                if (!(round % 20))
                    sleepSeconds(0.002);
                return true;
            });
            if (isLast && !notifiesUnderLock)
                allArrived.notifyAll();
        }
    });
    shouldBe(arrived, count * 200);
}

// One that has been notified gets the lock from threads that keep taking it.
{
    const lock = new Lock, condition = new Condition;
    let isDone = false;
    inParallel(4, index => {
        if (!index) {
            lock.hold(() => {
                condition.wait(lock);
                isDone = true;
            });
        }
        while (!lock.hold(() => (condition.notify(), sleepSeconds(0.0002), isDone))) { }
    });
}
