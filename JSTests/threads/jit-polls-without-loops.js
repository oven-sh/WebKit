//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--ignoreDFGRefusalsForThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadTimeSlice=50")
load("./resources/harness.js", "caller relative");

// None of these has a loop or ends by itself. If one did not poll, it would hold up the collector and the other Threads of its carrier.
let isDone = true;

function tree(depth, missing) {
    if (isDone || !depth)
        return missing === undefined ? 0 : 1;
    return tree(depth - 1) + tree(depth - 1);
}

function self(turns) {
    "use strict";
    return isDone || !turns ? 0 : self(turns - 1);
}

function ping(turns) {
    "use strict";
    return isDone || !turns ? 0 : pong(turns - 1);
}

function pong(turns) {
    "use strict";
    return ping(turns);
}

function inlinesSelf(turns) {
    return self(turns) + 0;
}

function overflow(depth) {
    return overflow(depth + 1) + 1;
}

function warmUp(spin, argument, count) {
    let sum = 0;
    while (count--)
        sum += spin(argument);
    return sum;
}

for (const [spin, short, endless] of [[tree, 3, 100], [self, 5, Infinity], [ping, 5, Infinity], [inlinesSelf, 5, Infinity]]) {
    const state = { warm: 0 };
    isDone = false;
    const threads = Array.from({ length: 3 }, () => new Thread(() => {
        shouldBe(warmUp(spin, short, 3 * testLoopCount), 0);
        for (let i = 0; i < 5; i++)
            shouldThrow(() => overflow(0), RangeError);
        Atomics.add(state, "warm", 1);
        Atomics.notify(state, "warm");
        return spin(endless);
    }));
    for (let warm; (warm = Atomics.load(state, "warm")) < threads.length;)
        Atomics.wait(state, "warm", warm);
    for (let i = 0; i < 10; i++) {
        Atomics.wait(state, "warm", threads.length, 2);
        edenGC();
    }
    isDone = true;
    for (const thread of threads)
        shouldBe(thread.join(), 0);
}
