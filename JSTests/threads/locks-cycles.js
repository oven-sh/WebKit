//@ requireOptions("--useJSThreads=1", "--sleepAroundThreadLocks=8")
load("./resources/harness.js", "caller relative");

// A step locks the thread's own object and then the next one's, so each thread holds what another waits for.
function inRing(count, make, step) {
    const ring = Array.from({ length: count }, () => Object.defineProperty(make(), "steps", { value: 0, writable: true }));
    const steps = inParallel(count, index => {
        let steps = 0;
        for (; ring.some(each => each.steps < 200); ++steps) {
            ++ring[index].steps;
            step(ring[index], ring[(index + 1) % count]);
        }
        return steps;
    });
    ring.forEach((each, index) => shouldBe(each.steps, steps[index]));
}

for (const count of [2, 3]) {
    // The second lock is for reading, so one of the threads borrows it.
    inRing(count, () => ({ a: 0, b: 0 }), (own, other) => {
        Object.assign(own, other);
        shouldBe(own.a, own.b);
        Object.assign(own, { a: own.steps, b: own.steps });
    });

    // The second lock is for making a prototype, so one of the threads backs off.
    inRing(count, () => function () { }, (own, other) => {
        own.prototype = other;
        shouldBe(Object.getPrototypeOf(new own), other);
    });
}
