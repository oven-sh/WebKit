function assert(condition, message = "assertion failed") {
    if (!condition)
        throw new Error(message);
}

function shouldBe(actual, expected) {
    if (!Object.is(actual, expected))
        throw new Error(`expected ${String(expected)}, got ${String(actual)}`);
}

function shouldThrow(func, errorType) {
    try {
        func();
    } catch (error) {
        assert(error instanceof errorType, `expected ${errorType.name}, got ${error}`);
        return error;
    }
    throw new Error(`expected ${errorType.name}, but nothing was thrown`);
}

// Calls func(index) on that many threads, which all start at the same time. Returns their results.
function inParallel(count, func) {
    const gate = { waiting: count };
    const threads = Array.from({ length: count }, (_, index) => new Thread(() => {
        if (Atomics.sub(gate, "waiting", 1) === 1)
            Atomics.notify(gate, "waiting");
        for (let waiting; waiting = Atomics.load(gate, "waiting");)
            Atomics.wait(gate, "waiting", waiting);
        return func(index);
    }));
    return threads.map(thread => thread.join());
}
