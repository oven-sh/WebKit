//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useFTLJIT=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadTimeSlice=50")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

if ($vm.useDFGJIT() && $vm.useFTLJIT())
    requiredTier = 3;

// None of these has a loop or ends by itself. If one did not poll, it would hold up the collector and the other Threads of its carrier.
let isDone = true;

// They return the tier that they end in. The arguments that make them go on have the same types, so nothing exits.
function tree(depth, stride, missing) {
    if (isDone | !depth)
        return missing === undefined ? +currentTier() : -1;
    return tree(depth - 1, stride) & tree(depth - 1, stride);
}

function self(turns, stride) {
    "use strict";
    return isDone | !turns ? +currentTier() : self(turns - stride, stride);
}

function ping(turns, stride) {
    "use strict";
    return isDone | !turns ? +currentTier() : pong(turns - stride, stride);
}

function pong(turns, stride) {
    "use strict";
    return ping(turns, stride);
}

function inlinesSelf(turns, stride) {
    return self(turns, stride) + 0;
}

function overflow(depth) {
    return overflow(depth + 1) + 1;
}

for (const spin of [tree, self, ping, inlinesSelf]) {
    const state = { warm: 0 };
    isDone = false;
    const threads = Array.from({ length: 3 }, () => new Thread(() => {
        const tier = warmUp(() => spin(3, 1), 1000000);
        for (let i = 0; i < 5; i++)
            shouldThrow(() => overflow(0), RangeError);
        Atomics.add(state, "warm", 1);
        Atomics.notify(state, "warm");
        checkedTier(spin(100, 0));
        return tier;
    }));
    for (let warm; (warm = Atomics.load(state, "warm")) < threads.length;)
        Atomics.wait(state, "warm", warm);
    for (let i = 0; i < 10; i++) {
        Atomics.wait(state, "warm", threads.length, 2);
        edenGC();
    }
    isDone = true;
    for (const thread of threads)
        assert(thread.join() >= requiredTier, `${spin.name} was not compiled`);
}
