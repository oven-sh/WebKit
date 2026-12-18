//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadTimeSlice=50")
load("./resources/harness.js", "caller relative");

const set = (state, key) => (Atomics.store(state, key, 1), Atomics.notify(state, key));
const wait = (state, key) => Atomics.wait(state, key, 0);
const takeClaimWhileDeferring = key => $vm.withCollectionsDeferred(() => $vm.withModuleClaim(key, () => { }));
const joinAll = threads => threads.map(thread => thread.join());

function spinUntil(state, key) {
    for (const end = preciseTime() + 20; !Atomics.load(state, key);)
        assert(preciseTime() < end, `no other Thread has run to set ${key}`);
}

// What a waiting Thread has deferred does not keep another from being preempted. The first to defer is also the first to stop.
{
    const state = { first: 0, second: 0, spins: 0, firstEnded: 0, secondEnded: 0 };
    joinAll([
        new Thread(() => ($vm.withCollectionsDeferred(() => (set(state, "first"), wait(state, "spins"))), set(state, "firstEnded"))),
        new Thread(() => (wait(state, "first"), $vm.withCollectionsDeferred(() => (set(state, "second"), wait(state, "firstEnded"))), set(state, "secondEnded"))),
        new Thread(() => (wait(state, "second"), set(state, "spins"), spinUntil(state, "secondEnded"))),
    ]);
}

// Nor one that join() runs on top of it.
{
    const state = { spins: 0, ended: 0 };
    joinAll([
        new Thread(() => (wait(state, "spins"), set(state, "ended"))),
        new Thread(() => $vm.withCollectionsDeferred(() => new Thread(() => (set(state, "spins"), spinUntil(state, "ended"))).join())),
    ]);
}

// What it has deferred itself still does, also after a wait.
{
    const state = { waits: 0, spins: 0, hasRun: 0 };
    joinAll([
        new Thread(() => $vm.withCollectionsDeferred(() => (set(state, "waits"), wait(state, "spins"), set(state, "hasRun")))),
        new Thread(() => $vm.withCollectionsDeferred(() => {
            wait(state, "waits");
            set(state, "spins");
            for (const end = preciseTime() + 0.03; preciseTime() < end;)
                shouldBe(Atomics.load(state, "hasRun"), 0);
        })),
    ]);
}

// The carrier is kept for 50 ms. A busy machine can take as long.
function shouldBePrompt(name, measure) {
    for (let attempt = 0; measure() >= 45; attempt++)
        assert(attempt < 100, `the carrier is kept ${name}`);
}

// The first Thread waits for the claim. The second then spins until that one is through, and returns how late it began.
function startWaiterAndSpinner(state) {
    Object.assign(state, { claimed: 0, defers: 0, spins: 0, ended: 0, start: 0, never: 0 });
    return [
        new Thread(() => {
            wait(state, "claimed");
            $vm.withCollectionsDeferred(() => (state.start = performance.now(), set(state, "defers"), takeClaimWhileDeferring(state)));
            set(state, "ended");
        }),
        new Thread(() => {
            wait(state, "defers");
            const delay = performance.now() - state.start;
            set(state, "spins");
            spinUntil(state, "ended");
            return delay;
        }),
    ];
}

const claimUntil = (state, func) => $vm.withModuleClaim(state, () => (set(state, "claimed"), func()));

shouldBePrompt("from the owner of the claim", () => {
    const state = { };
    return joinAll([...startWaiterAndSpinner(state), new Thread(() => claimUntil(state, () => wait(state, "spins")))])[1];
});

shouldBePrompt("after the claim has ended", () => {
    const state = { };
    const threads = startWaiterAndSpinner(state);
    claimUntil(state, () => (wait(state, "defers"), Atomics.wait(state, "never", 0, 5)));
    return joinAll(threads)[1];
});

shouldBePrompt("from another Thread that defers collections", () => {
    const state = { otherDefers: 0 };
    const threads = [...startWaiterAndSpinner(state), new Thread(() => $vm.withCollectionsDeferred(() => (set(state, "otherDefers"), wait(state, "spins"))))];
    wait(state, "otherDefers");
    claimUntil(state, () => wait(state, "spins"));
    return joinAll(threads)[1];
});

// The owner is elsewhere, so the waiter keeps its carrier, and no other is made. But not for good, since the owner needs the next Thread.
{
    const state = { };
    const threads = startWaiterAndSpinner(state);
    claimUntil(state, () => (wait(state, "defers"), threads.push(new Thread(() => { })), wait(state, "spins")));
    const delay = joinAll(threads)[1];
    assert(delay >= 45, `another Thread ran after ${delay} ms`);
    shouldBe($vm.numberOfThreadVMs(), 1);
}
