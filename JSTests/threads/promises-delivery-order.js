//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Each adds a reaction to a promise that is settled already, and calls `log` from it.
const ways = {
    then: (promise, log) => promise.then(log, log),
    catch: (promise, log) => promise.then(() => Promise.reject()).catch(log),
    finally: (promise, log) => promise.finally(log).catch(() => { }),
    await: async (promise, log) => { try { await promise; } catch { } log(); },
    forAwait: async (promise, log) => { try { for await (const value of [promise]) { } } catch { } log(); },
    all: (promise, log) => Promise.all([1, promise]).then(log, log),
    race: (promise, log) => Promise.race([promise, new Promise(() => { })]).then(log, log),
    resolveWith: (promise, log) => new Promise(resolve => resolve(promise)).then(log, log),
    returned: (promise, log) => (async () => promise)().then(log, log),
};

const makers = {
    async: () => (async () => 1)(),
    asyncWithoutValue: () => (async () => { })(),
    resolve: () => Promise.resolve(1),
    resolveWithoutValue: () => Promise.resolve(),
    constructor: () => new Promise(resolve => resolve(1)),
    withResolvers: () => { const { promise, resolve } = Promise.withResolvers(); resolve(1); return promise; },
    reject: () => Promise.reject(1),
    asyncThrow: () => (async () => { throw 1; })(),
};

async function test() {
    const add = (log, name) => () => { log.push(name); };
    for (const how of ["resolve", "reject"]) {
        for (const [way, later] of Object.entries(ways)) {
            const [first, second, last] = [0, 1, 2].map(() => Promise.withResolvers());
            const log = [];
            first.promise.then(add(log, "first"), add(log, "first"));
            second.promise.then(add(log, "second"), add(log, "second"));
            // The last is settled by a Thread that only knows by the join that the others are.
            new Thread(() => {
                new Thread(() => { first[how](1); second[how](2); }).join();
                last[how](3);
            }).join();
            await Promise.all([later(last.promise, add(log, "last")), later(last.promise, add(log, "again"))]);
            shouldBe(`${way}: ${log}`, `${way}: first,second,last,again`);

            // All reactions to one promise run in the order in which they were added, also if some are added after it has been settled.
            const both = Promise.withResolvers();
            const logOfBoth = [];
            later(both.promise, add(logOfBoth, "early"));
            new Thread(both[how], 4).join();
            await later(both.promise, add(logOfBoth, "late"));
            shouldBe(`${way}: ${logOfBoth}`, `${way}: early,late`);
        }
    }

    // A Thread makes the last promise when it is settled already.
    for (const [name, make] of Object.entries(makers)) {
        for (const [way, later] of Object.entries(ways)) {
            const first = Promise.withResolvers();
            const log = [];
            const isDone = first.promise.then(add(log, "first"));
            const made = new Thread(() => {
                first.resolve();
                return [make()];
            }).join()[0];
            await later(made, add(log, "made"));
            await isDone;
            shouldBe(`${name} ${way}: ${log}`, `${name} ${way}: first,made`);
        }
    }

    // A thread goes on at once with what it has settled itself, as it would alone.
    {
        const [other, own] = [0, 1].map(() => Promise.withResolvers());
        const log = [];
        const isDone = other.promise.then(add(log, "other"));
        new Thread(other.resolve).join();
        own.resolve();
        own.promise.then(add(log, "own"));
        await isDone;
        shouldBe(log.join(), "own,other");
    }

    // Nobody handles these two until they are settled, which counts as in time.
    {
        const [other, failed] = [0, 1].map(() => Promise.withResolvers());
        other.promise.then(() => { });
        new Thread(() => { other.resolve(); failed.reject(new RangeError); }).join();
        await shouldReject(failed.promise, RangeError);
    }
}

// The first Thread to react to a promise settles another one, when the last may not have been sent its reaction yet.
async function testSeveralDeliveries() {
    for (const isWaitedFor of [false, true]) {
        for (let round = 0; round < 40; round++) {
            const [first, second] = [0, 1].map(() => Promise.withResolvers());
            const state = { waiting: 0, isSettled: 0 };
            const log = [];
            const react = callback => new Thread(() => {
                const done = first.promise.then(callback);
                Atomics.add(state, "waiting", 1);
                return done;
            });
            const threads = [];
            for (let i = 0; i < 10; i++) {
                threads.push(react(i ? () => { } : () => {
                    second.resolve();
                    Atomics.store(state, "isSettled", 1);
                }));
                while (Atomics.load(state, "waiting") <= i);
            }
            const jobs = [first.promise.then(() => log.push("first"))];
            const addSecond = () => jobs.push(second.promise.then(() => log.push("second")));
            if (isWaitedFor)
                addSecond();
            threads.push(new Thread(first.resolve));
            while (!Atomics.load(state, "isSettled"));
            if (!isWaitedFor)
                addSecond();
            await Promise.all(jobs);
            shouldBe(`${isWaitedFor} ${log}`, `${isWaitedFor} first,second`);
            for (const thread of threads)
                await thread.asyncJoin();
        }
    }
}

// For the code that the optimizing compilers make for it.
const makeResolved = value => Promise.resolve(value);
noInline(makeResolved);
for (let i = 0; i < testLoopCount; i++)
    makeResolved(i);
makers.optimizedResolve = () => makeResolved(1);

asyncTest(async () => {
    for (let i = 0; i < 20; i++) {
        await test();
        await new Thread(test).asyncJoin();
    }
    await testSeveralDeliveries();
    shouldBe($vm.numberOfUntakenDeliveries(), 0);

    // A terminated Thread leaves none behind.
    const { promise, resolve } = Promise.withResolvers();
    const state = { isWaiting: false };
    const thread = new Thread(() => {
        promise.then(() => { });
        Atomics.store(state, "isWaiting", true);
        for (;;) { }
    });
    while (!Atomics.load(state, "isWaiting"));
    resolve();
    shouldBe($vm.numberOfUntakenDeliveries(), 1);
    $vm.terminateThreads();
    shouldThrow(() => thread.join(), Error);
    // join() can return before the Thread has put its inbox away.
    const deadline = performance.now() + 30000;
    while ($vm.numberOfUntakenDeliveries() && performance.now() < deadline)
        sleepSeconds(0.001);
    shouldBe($vm.numberOfUntakenDeliveries(), 0);
});
