//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Runs a function on another thread and waits for it, without setting this one aside.
const mailbox = { work: null, isOpen: true };
new Thread(() => {
    while (mailbox.isOpen) {
        const work = Atomics.load(mailbox, "work");
        if (work) {
            work();
            Atomics.store(mailbox, "work", null);
        }
    }
});
function meanwhile(work) {
    mailbox.work = work;
    while (mailbox.work) { }
}
const disturb = regExp => meanwhile(() => { regExp.lastIndex = 1; });
const text = "aa bb cc dd";

function ownStores() {
    for (const regExp of [/\w+ ?/g, /\w+ ?/y, new RegExp("\\w+ ?", "g"), new RegExp(/\w+ ?/y), new class extends RegExp { }("\\w+ ?", "g")]) {
        regExp.lastIndex = 3;
        disturb(regExp);
        shouldBe(regExp.test(text), true);
        disturb(regExp);
        shouldBe(regExp.lastIndex, 6);
        shouldBe(regExp.exec(text)[0], "cc ");
        disturb(regExp);
        shouldBe(JSON.stringify(Object.getOwnPropertyDescriptor(regExp, "lastIndex")), `{"value":9,"writable":true,"enumerable":false,"configurable":false}`);
        shouldBe(Object.create(regExp).lastIndex, 9);
        shouldBe(text.search(regExp), 0);
        shouldBe(regExp[Symbol.matchAll](text).next().value[0], "dd");
        shouldBe(regExp.test(""), false);
        disturb(regExp);
        shouldBe(regExp.lastIndex, 0);
    }

    const regExp = /\w+/g;
    regExp.lastIndex = 0;
    disturb(regExp);
    shouldBe(regExp.lastIndex, 0);
    for (const value of [-0, NaN, 3.5, 2 ** 40, "3", undefined, null, 3n, Symbol(), { }]) {
        Object.defineProperty(regExp, "lastIndex", { value });
        disturb(regExp);
        shouldBe(regExp.lastIndex, value);
    }
}

function whatTheEngineDoes() {
    const regExps = Array.from({ length: 2000 }, () => /\w+/g);
    regExps.forEach((regExp, i) => { regExp.lastIndex = { i, valueOf: () => 6 }; });
    meanwhile(() => {
        for (const regExp of regExps)
            regExp.lastIndex = 1;
        new ArrayBuffer(8).transfer();
        fullGC();
    });
    edenGC();
    fullGC();
    new Map([[1, 2]]).set(eval("[3].concat(4)"), new Error().stack);
    regExps.forEach((regExp, i) => {
        shouldBe(regExp.lastIndex.i, i);
        shouldBe(regExp.exec(text)[0], "cc");
    });

    // A new RegExp at the address of a dead one does not get its value.
    for (let round = 0; round < 4; ++round) {
        for (let i = 0; i < 2000; ++i) {
            const regExp = /a/g;
            shouldBe(regExp.lastIndex, 0);
            regExp.lastIndex = 5;
        }
        (round & 1 ? fullGC : edenGC)();
    }

    // Nor if the dead ones are few among many that are old.
    const old = Array.from({ length: 8000 }, () => Object.assign(/a/g, { lastIndex: 7 }));
    fullGC();
    for (let round = 0; round < 8; ++round) {
        for (let i = 0; i < 1000; ++i) {
            const regExp = /a/g;
            shouldBe(regExp.lastIndex, 0);
            regExp.lastIndex = i & 1 ? 5 : "5";
        }
        edenGC();
    }
    assert(old.every(regExp => regExp.lastIndex === 7));
}

function readOnly() {
    for (const freeze of [Object.freeze, regExp => Object.defineProperty(regExp, "lastIndex", { writable: false })]) {
        const here = /\w+/g;
        here.lastIndex = 3;
        disturb(here);
        freeze(here);
        shouldBe(here.lastIndex, 3);
        shouldBe(new Thread(() => here.lastIndex).join(), 3);

        const there = /\w+/g;
        there.lastIndex = 3;
        disturb(there);
        meanwhile(() => freeze(there));
        shouldBe(there.lastIndex, 1);
        shouldBe(Reflect.set(there, "lastIndex", 3), false);
        shouldThrow(() => there.test(text), TypeError);
    }
}

async function synchronization() {
    const regExp = /\w+/g;
    const diverge = () => {
        regExp.lastIndex = 3;
        disturb(regExp);
        shouldBe(regExp.lastIndex, 3);
    };
    const lock = new Lock, ended = new Thread(() => { }), words = new Int32Array(new SharedArrayBuffer(4));
    const points = [
        () => lock.hold(() => shouldBe(regExp.lastIndex, 3)),
        () => lock.hold(diverge),
        () => new Condition().notify(),
        () => new Thread(() => { }),
        () => ended.join(),
        () => shouldBe(Atomics.load(regExp, "lastIndex"), 3),
        () => shouldBe(Atomics.add(regExp, "lastIndex", 0), 3),
    ];
    for (const name of ["load", "store", "add", "exchange", "compareExchange", "wait", "waitAsync", "notify"])
        points.push(() => Atomics[name](words, 0, 0, 0), () => Atomics[name]({ word: 0 }, "word", 0, 0));
    for (const point of points) {
        diverge();
        point();
        shouldBe(regExp.lastIndex, 3);
    }

    for (let i = 0; i < 3; ++i) {
        diverge();
        await i;
        shouldBe(regExp.lastIndex, 3);
    }
    shouldBe(await new Promise(resolve => setTimeout(() => {
        setTimeout(() => resolve(regExp.lastIndex));
        diverge();
    })), 3);
}

function sharedIterator() {
    for (const regExp of [/\w+/g, new class extends RegExp { }("\\w+", "g")]) {
        const matches = text.matchAll(regExp);
        shouldBe(matches.next().value[0], "aa");
        meanwhile(() => matches.next());
        shouldBe(matches.next().value[0], "cc");
    }
}

async function asyncGeneratorThatAwaitsAnotherThread() {
    const regExp = /\w+/g, { promise, resolve } = Promise.withResolvers();
    const generator = (async function* () {
        regExp.test(text);
        await promise;
        yield regExp.exec(text)[0];
        yield regExp.exec(text)[0];
    })();
    const first = generator.next();
    new Thread(resolve).join();
    shouldBe((await first).value, "bb");
    shouldBe((await generator.next()).value, "cc");
}

const numbers = Array.from({ length: 40 }, (_, i) => i).join();

// Two threads take turns to settle what the loop awaits. They use plain variables, so that only the awaits synchronize.
async function loopThatAwaitsOtherThreads() {
    const regExp = /\d+/g, found = [], next = [null, null];
    let isDone = false;
    const threads = [0, 1].map(index => new Thread(async () => {
        while (!isDone) {
            const resolve = next[index];
            if (resolve) {
                next[index] = null;
                resolve();
            }
            await null;
        }
    }));
    (async () => {
        for (let match; found.length <= 40 && (match = regExp.exec(numbers));) {
            const index = found.push(match[0]) & 1;
            await new Promise(resolve => Promise.resolve().then(() => { next[index] = resolve; }));
        }
        isDone = true;
    })();
    await Promise.all(threads.map(thread => thread.asyncJoin()));
    shouldBe(found.join(), numbers);
}

function turnsUnderLock() {
    for (const waits of [false, true]) {
        const regExp = /\d+/g, lock = new Lock, condition = new Condition, found = [];
        inParallel(2, index => {
            for (let isDone = false; !isDone;) {
                lock.hold(() => {
                    while (!(isDone = found.length === 40)) {
                        if (found.length % 2 === index) {
                            condition.notify();
                            found.push(regExp.exec(numbers)?.[0]);
                        } else if (waits)
                            condition.wait(lock);
                        else
                            return;
                    }
                });
            }
        });
        shouldBe(found.join(), found.map((_, i) => i >> 1).join());
    }
}

function loopsThatBeginAtZero() {
    const regExp = /\d+/g;
    regExp.test(numbers);
    inParallel(4, () => {
        for (let i = 0; i < 50; ++i) {
            let count = 0;
            while (regExp.exec(numbers))
                ++count;
            shouldBe(count, 40);
        }
    });
    shouldBe(regExp.lastIndex, 1);
}

function threadsThatAreSetAside() {
    for (const length of [1, 8, 9, 600]) {
        const regExps = Array.from({ length }, () => /a/y);
        const descend = depth => {
            regExps.forEach((regExp, i) => {
                shouldBe(regExp.lastIndex, 0);
                regExp.lastIndex = i === 100 ? [depth + i] : depth + i;
            });
            for (let i = 0; i < 2; ++i) {
                new Thread(depth > 1 ? descend : i ? fullGC : edenGC, depth - 1).join();
                regExps.forEach((regExp, i) => shouldBe(+regExp.lastIndex, depth + i));
            }
        };
        descend(3);
    }
}

function tokenizers() {
    const spaces = / */y;
    inParallel(4, index => {
        const source = "x".repeat(index) + " ".repeat(index) + "x";
        for (let i = 0; i < 2000; ++i) {
            spaces.lastIndex = index;
            shouldBe(spaces.test(source) ? spaces.lastIndex : -1, 2 * index);
        }
    });
}

asyncTest(async () => {
    try {
        for (const test of [ownStores, whatTheEngineDoes, readOnly, synchronization, sharedIterator])
            await test();
    } finally {
        mailbox.isOpen = false;
    }
    for (const test of [turnsUnderLock, loopsThatBeginAtZero, threadsThatAreSetAside, tokenizers, asyncGeneratorThatAwaitsAnotherThread, loopThatAwaitsOtherThreads])
        await test();
});
