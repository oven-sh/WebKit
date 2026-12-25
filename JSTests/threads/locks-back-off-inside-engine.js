//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Every thread of the cycle holds a lock of the engine and wants to change a cell. Returns whose outer array has stayed as it was.
function runCycle(...orders) {
    const missingThreads = new Int32Array(new SharedArrayBuffer(4)).fill(orders.length);
    return inParallel(2 * orders.length, id => {
        const [outer, second, third] = orders[id % orders.length];
        if (id < orders.length)
            return $vm.lockAroundEngineLock(outer, second, third, missingThreads);
        while (Atomics.load(missingThreads, 0)) { }
        outer.push(0);
    }).slice(0, orders.length);
}

for (let round = 0; round < 10; ++round) {
    const [a, b, c, x, y, z] = Array.from({ length: 6 }, () => []);

    shouldBe(runCycle([x, a, b], [y, b, a]).join(), "true,true");
    shouldBe(runCycle([x, a, b], [y, b, c], [z, c, a]).join(), "true,true,true");

    // Only one of the two can get out of the way without its outer cell.
    shouldBe(runCycle([a, null, b], [y, b, a]).join(), "true,true");

    // Neither can. The rules forbid this, and it still comes to an end.
    assert(runCycle([a, null, b], [b, null, a]).includes(true));
}
