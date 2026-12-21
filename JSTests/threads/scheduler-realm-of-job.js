//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadTimeSlice=200")
load("./resources/harness.js", "caller relative");

// The Threads of one VM do not leave their jobs in the order in which they entered them.
// A revoked Proxy that no function has called throws in the realm of the running job.
const realms = [createGlobalObject(), createGlobalObject()];
const { proxy: revoked, revoke } = Proxy.revocable(() => { }, { });
revoke();

// Returns once the Thread is in a job of the realm. The next job of the same checkpoint calls the Proxy.
function startInJob(realm, stay) {
    const [hasEntered, mayLeave] = [new Latch, new Latch];
    let error;
    const thread = new Thread(() => {
        realm.Promise.resolve().then(() => {
            hasEntered.open();
            stay(mayLeave);
        }).then(revoked).catch(reason => { error = reason; });
        drainMicrotasks();
    });
    hasEntered.wait();
    return function finish() {
        mayLeave.open();
        thread.join();
        assert(error instanceof realm.TypeError, `not of the job's realm: ${error}`);
    };
}

function newThreadShouldBeInNoJob() {
    const error = shouldThrow(() => new Thread(revoked).join(), TypeError);
    assert(error.message.includes("revoked"), error);
}

const wait = latch => latch.wait();
const spin = latch => { while (!Atomics.load(latch, "isOpen")); };

for (const stay of [wait, spin]) {
    for (const finish of realms.map(realm => startInJob(realm, stay))) {
        newThreadShouldBeInNoJob();
        finish();
    }
    newThreadShouldBeInNoJob();
}

// join() runs the new Thread on top of the job.
startInJob(realms[0], newThreadShouldBeInNoJob)();

const finishers = [wait, spin].flatMap(stay => realms.map(realm => startInJob(realm, stay)));
$vm.terminateThreads();
for (const finish of finishers)
    shouldBe(shouldThrow(finish, Error).message, "Thread was terminated");
