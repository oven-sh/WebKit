//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--destroy-vm")
load("./resources/harness.js", "caller relative");
load("./resources/promises.js", "caller relative");

// Calls func on a thread, and terminates that when func calls its argument.
function terminateIn(func) {
    const ready = new Latch;
    const thread = new Thread(func, () => {
        ready.open();
        for (;;) { }
    });
    ready.wait();
    $vm.terminateThreads();
    shouldThrow(() => thread.join(), Error);
}

// What the thread has settled stays settled. The jobs that it had queued never run, not on a later thread either.
{
    const { promise, resolve, reject } = Promise.withResolvers();
    const ofMainThread = promise.then(() => { });
    let derived;
    terminateIn(stop => {
        derived = promise.then(() => { });
        resolve({ kept: true });
        stop();
    });
    fullGC();
    inParallel(2, () => reject());
    shouldBe(outcomeOf(promise).value.kept, true);
    shouldBe(outcomeOf(derived).status, "pending");
    shouldBe(outcomeOf(ofMainThread).status, "fulfilled");
}

// It leaves no lock behind when it ends in the middle of resolving.
{
    const { promise, resolve } = Promise.withResolvers();
    terminateIn(stop => resolve({ get then() { stop(); } }));
    resolve();
    shouldBe(outcomeOf(promise).status, "pending");
}

// A body that was cut short is not entered again.
{
    let generator;
    terminateIn(stop => (generator = function* () { stop(); }()).next());
    shouldThrow(() => generator.next(), TypeError);

    terminateIn(stop => (generator = async function* () { stop(); }()).next());
    shouldBe(outcomeOf(generator.next()).status, "pending");
}

// A realm is destroyed, by a collection or with the VM, while it has tickets of other threads.
for (const getRealm of [createGlobalObject, () => globalThis]) {
    const realms = times(4, getRealm);
    terminateIn(stop => {
        for (const realm of realms.splice(0)) {
            realm.Atomics.waitAsync({ word: 0 }, "word", 0);
            realm.Atomics.waitAsync(new Int32Array(new SharedArrayBuffer(4)), 0, 0);
        }
        stop();
    });
    fullGC();
}
