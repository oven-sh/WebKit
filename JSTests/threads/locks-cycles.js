//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Each of these locks two objects. The threads go round a ring, so that each holds what its neighbor waits for.
function inRing(count, make, step, check) {
    const steps = 1500;
    const ring = Array.from({ length: count }, (_, index) => make(index));
    inParallel(count, index => {
        for (let i = 1; i <= steps; ++i)
            step(ring[index], ring[(index + 1) % count], i);
    });
    ring.forEach(each => check(each, steps));
}

for (const count of [2, 3]) {
    inRing(count, index => Object.defineProperty({ a: index, b: index }, "steps", { value: 0, writable: true }), (own, other) => {
        Object.assign(own, other);
        ++own.steps;
    }, (own, steps) => {
        shouldBe(own.steps, steps);
        shouldBe(Object.keys(own).join(), "a,b");
    });

    inRing(count, () => new Array(64).fill(0), (own, other, i) => {
        own.fill(i);
        const both = own.concat(other);
        shouldBe(both.length, 128);
        shouldBe(both[63], i);
        shouldBe(both[64], both[127]);
    }, (own, steps) => shouldBe(own[0], steps));

    inRing(count, () => new Set(["both"]), (own, other, i) => {
        own.add(i);
        assert(own.intersection(other).has("both"));
        assert(own.delete(i));
    }, own => shouldBe(own.size, 1));

    inRing(count, () => ({ steps: 0 }), (own, other) => {
        Reflect.setPrototypeOf(own, other);
        shouldBe(own.absent, undefined);
        Object.setPrototypeOf(own, null);
        ++own.steps;
    }, (own, steps) => shouldBe(own.steps, steps));
}
