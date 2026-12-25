//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const count = 2000;

function makeRegistry() {
    const calls = new Map;
    const registry = new FinalizationRegistry(held => {
        assert(!calls.has(held.id));
        calls.set(held.id, Thread.current);
    });
    return { registry, calls };
}

function fill({ registry }) {
    inParallel(4, thread => {
        for (let id = thread; id < count; id += 4) {
            const token = { };
            registry.register({ }, { id }, id % 3 ? { } : undefined);
            registry.register(token, { id: "unregistered" }, token);
            assert(registry.unregister(token));
        }
    });
}

async function shouldCallBackHere({ calls }) {
    for (let attempt = 0; calls.size < count - 20; ++attempt) {
        assert(attempt < 100, `only ${calls.size} callbacks`);
        fullGC();
        await new Thread(() => { }).asyncJoin();
    }
    assert(!calls.has("unregistered"));
    for (const thread of calls.values())
        shouldBe(thread, Thread.current);
}

async function test(state) {
    states.push(state);
    fill(state);
    await shouldCallBackHere(state);
}

const states = [];
asyncTest(async () => {
    // The callback runs on the thread that made the registry.
    await test(makeRegistry());
    await new Thread(() => test(makeRegistry())).asyncJoin();

    // A registry does not keep its thread alive, and goes to the main thread after it.
    await test(new Thread(makeRegistry).join());

    // Nothing is lost if the thread ends with callbacks due.
    const state = new Thread(() => {
        const state = makeRegistry();
        fill(state);
        fullGC();
        return state;
    }).join();
    for (const id of state.calls.keys())
        state.calls.set(id, Thread.current);
    states.push(state);
    await shouldCallBackHere(state);
});
