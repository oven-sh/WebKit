//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/promises.js", "caller relative");

function collectAndReuse(collect) {
    collect();
    times(2000, i => Promise.resolve({ garbage: [i] }).then(() => i));
    drainMicrotasks();
}

// The queue of a blocked thread is all that refers to the jobs of one that has ended. For the others, it is the list of what the root was sent.
for (const [collect, adderHasEnded] of [[edenGC, false], [fullGC, false], [edenGC, true], [fullGC, true]]) {
    const seen = [];
    const rounds = times(3, () => ({ start: new Latch, queued: new Latch, settle: null }));
    const finish = new Latch;
    const thread = new Thread(() => {
        for (const round of rounds) {
            round.start.wait();
            round.settle.splice(0).forEach(settle => settle());
            round.queued.open();
        }
        finish.wait();
    });
    rounds.forEach((round, index) => {
        const add = () => times(100, i => {
            const { promise, resolve } = Promise.withResolvers();
            (async local => { const value = await promise; seen.push(local.list[0] + value.list[0]); })({ list: [index * 100] });
            return resolve.bind(null, { list: [i] });
        });
        round.settle = adderHasEnded ? new Thread(add).join() : add();
        round.start.open();
        round.queued.wait();
        collectAndReuse(collect);
    });
    finish.open();
    thread.join();
    shouldBe(seen.join(), times(300, i => i).join());
}

// An old promise and an old async generator are all that refer to what threads that have ended added to them.
{
    const { promise, resolve } = Promise.withResolvers();
    const generator = async function* () {
        await promise;
        for (;;) {
            const value = yield;
            total += value.list[0];
        }
    }();
    let total = 0;
    generator.next();
    fullGC();
    for (let round = 0; round < 4; ++round) {
        inParallel(2, () => {
            times(100, () => {
                const local = { list: [1] };
                promise.then(() => { total += local.list[0]; });
                generator.next({ list: [1000] });
            });
        });
        edenGC();
        inParallel(2, () => collectAndReuse(() => { }));
    }
    new Thread(resolve).join();
    drainMicrotasks();
    shouldBe(total, 800 * 1001);
}

// A thread remembers the code of the async generators that it has resumed. That code dies in another thread's collection.
for (let round = 0; round < 10; ++round) {
    const generators = times(8, i => eval(`(async function* () { yield ${round * 8 + i}; })`)());
    new Thread(() => {
        generators.splice(0).forEach((generator, i) => shouldBe(outcomeOf(generator.next()).value.value, round * 8 + i));
    }).join();
    fullGC();
}

// The jobs of a realm go to the thread that queues them, not to the one that made the realm.
{
    const realm = new Thread(createGlobalObject).join();
    const run = () => shouldBe(outcomeOf(realm.Promise.resolve().then(() => Thread.current)).value, Thread.current);
    run();
    inParallel(3, run);
}
