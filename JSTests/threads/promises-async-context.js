//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/lockstep.js", "caller relative");
load("./resources/promises.js", "caller relative");

function inContext(context, func) {
    const previous = $vm.asyncContext();
    $vm.setAsyncContext(context);
    try {
        return func();
    } finally {
        $vm.setAsyncContext(previous);
    }
}

const ways = [
    (promise, react) => promise.then(react, react),
    (promise, react) => promise.finally(react).catch(() => { }),
    (promise, react) => Promise.allSettled([promise]).then(react),
    async (promise, react) => { try { await promise; } catch { } react(); },
    async (promise, react) => { try { await { then: promise.then.bind(promise) }; } catch { } react(); },
    async (promise, react) => { try { for await (const _ of [promise]) { } } catch { } react(); },
    async (promise, react) => { try { for await (const _ of async function* () { yield promise; }()) { } } catch { } react(); },
    (promise, react) => async function* () { try { await promise; } catch { } react(); }().next(),
];

// A reaction has the context in which it was added, even if that is none, and leaves that of the settling thread alone.
for (const [how, adderHasEnded] of [["resolve", false], ["reject", false], ["resolve", true], ["reject", true]]) {
    for (const context of [["added"], undefined]) {
        for (const way of ways) {
            const deferred = Promise.withResolvers();
            const seen = [];
            const add = () => void inContext(context, () => way(deferred.promise, () => {
                seen.push(Thread.current, $vm.asyncContext());
                $vm.setAsyncContext(["residue"]);
            }));
            if (adderHasEnded)
                new Thread(add).join();
            else
                add();
            drainMicrotasks();
            const thread = new Thread(() => {
                const own = ["settler"];
                $vm.setAsyncContext(own);
                deferred[how]();
                drainMicrotasks();
                shouldBe($vm.asyncContext(), own);
            });
            thread.join();
            drainMicrotasks();
            shouldBe(seen.length, 2);
            shouldBe(seen[0], adderHasEnded ? thread : Thread.current);
            shouldBe(seen[1], context);
            shouldBe($vm.asyncContext(), undefined);
        }
    }
}

// The same when it is not known which thread gets to run the reaction.
const items = times(1000, () => ({ ...Promise.withResolvers(), calls: 0 }));
inLockstep(4, items, (item, thread, index) => {
    const context = [thread, index];
    inContext(context, () => {
        if (thread === index % 4)
            item.resolve();
        else
            ways[(index >> 2) % ways.length](item.promise, () => Atomics.add(item, "calls", $vm.asyncContext() === context ? 1 : 100));
        drainMicrotasks();
        shouldBe($vm.asyncContext(), context);
    });
});
for (const item of items)
    shouldBe(item.calls, 3);
