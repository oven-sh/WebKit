load("./harness.js", "caller relative");

// A case that fails does not hide the later ones. With the argument "verbose", those that pass are listed too.
var failedCases = 0;
function testCase(name, func) {
    try {
        func();
        if (globalThis.arguments?.[0] === "verbose")
            print(`PASS ${name}`);
    } catch (error) {
        failedCases++;
        print(`FAIL ${name} -- ${error}`);
    }
}

function pause(milliseconds) {
    Atomics.wait({ word: 0 }, "word", 0, milliseconds);
}

// Unlike an immediate join(), this never leaves the function to the native thread of the caller.
function started(func) {
    const latch = new Latch;
    const thread = new Thread(() => {
        latch.open();
        return func();
    });
    latch.wait();
    return thread;
}

// Who wants to stop the other threads lets go of its locks, and waits until release() is called or the time is up. The others go on.
// Returns whether the time was up.
function withStopsHeldUp(milliseconds, func) {
    const words = new Int32Array(new SharedArrayBuffer(12));
    const [isStraggling, isReady, isReleased] = [0, 1, 2];
    const set = index => {
        Atomics.store(words, index, 1);
        Atomics.notify(words, index);
    };
    const timer = started(() => {
        while (!Atomics.load(words, isStraggling))
            Atomics.wait(words, isStraggling, 0, 1);
        set(isReady);
        const result = Atomics.wait(words, isReleased, 0, milliseconds);
        Atomics.store(words, isStraggling, 0);
        return result === "timed-out";
    });
    const straggler = new Thread($vm.waitWithoutStopping, words);
    Atomics.wait(words, isReady, 0);
    try {
        func(() => set(isReleased));
    } finally {
        set(isReleased);
        straggler.join();
    }
    return timer.join();
}

// A race in which the threads do not meet proves nothing. The function says how many changes were accepted in the middle.
function untilAccepted(count, mostRounds, race) {
    let accepted = 0;
    for (let round = 0; round < mostRounds && accepted < count; round++)
        accepted += race(round);
    assert(accepted, "the threads never met");
}

// What a thread can do to a property, and what stateOf() says if that was accepted.
var changes = {
    "delete": { run: (target, key) => Reflect.deleteProperty(target, key), state: "absent" },
    "accessor": { run: (target, key) => Reflect.defineProperty(target, key, { get: () => "new" }), state: "accessor new" },
    "value": { run: (target, key) => Reflect.defineProperty(target, key, { value: "new", writable: true }), state: "value new" },
    "value alone": { run: (target, key) => Reflect.defineProperty(target, key, { value: "new" }), state: "value new" },
    "store to a receiver": { run: (target, key) => Reflect.set({ }, key, "new", target), state: "value new" },
    "store": {
        run(target, key) {
            "use strict";
            try {
                target[key] = "new";
                return true;
            } catch (error) {
                assert(error instanceof TypeError, error);
                return false;
            }
        },
        state: "value new",
    },
};

function stateOf(target, key) {
    const descriptor = Object.getOwnPropertyDescriptor(target, key);
    return descriptor ? `${"value" in descriptor ? "value" : "accessor"} ${target[key]}` : "absent";
}

function shouldHaveLevel(action, target) {
    assert(action === "freeze" ? Object.isFrozen(target) : Object.isSealed(target), `${action}() has left something out`);
}
