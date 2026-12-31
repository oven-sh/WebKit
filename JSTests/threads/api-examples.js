//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Parallel map, in place.
{
    const items = Array.from({ length: 20000 }, (_, n) => ({ n }));
    const transform = item => ({ item, text: "#" + item.n });
    const results = new Array(items.length);
    const next = { i: 0 };

    const workers = Array.from({ length: 8 }, () => new Thread(() => {
        for (;;) {
            const i = Atomics.add(next, "i", 1);
            if (i >= items.length)
                return;
            results[i] = transform(items[i]);
        }
    }));
    workers.forEach(t => t.join());

    shouldBe(next.i, items.length + 8);
    for (let i = 0; i < items.length; i++) {
        shouldBe(results[i].item, items[i]);
        shouldBe(results[i].text, "#" + i);
    }
}

// A shared cache.
{
    const cache = new Map();
    const lock = new Lock();
    const misses = { count: 0 };
    const compute = key => (Atomics.add(misses, "count", 1), { key });

    function memoized(key) {
        let hit;
        lock.hold(() => { hit = cache.get(key); });
        if (hit)
            return hit;
        const value = compute(key);
        lock.hold(() => { cache.set(key, value); });
        return value;
    }

    const useAll = () => {
        for (let i = 0; i < 500; i++)
            shouldBe(memoized("key" + i).key, "key" + i);
    };
    inParallel(4, useAll);
    shouldBe(cache.size, 500);
    const before = misses.count;
    inParallel(4, useAll);
    shouldBe(misses.count, before);
}

// Cancellation is a boolean.
{
    function* space(start) {
        for (;; start += 4)
            yield start;
    }
    function search(ctl, good) {
        return Array.from({ length: 4 }, (_, index) => new Thread(() => {
            for (const candidate of space(index)) {
                if (ctl.stop)
                    return null;
                if (good(candidate)) {
                    ctl.stop = true;
                    return candidate;
                }
            }
        }));
    }
    shouldBe(JSON.stringify(search({ stop: false }, n => n === 4002).map(t => t.join())), "[null,null,4002,null]");

    const ctl = { stop: false };
    const isSearching = new Latch;
    const threads = search(ctl, n => { if (n === 400) isSearching.open(); });
    isSearching.wait();
    ctl.stop = true;
    assert(threads.every(t => t.join() === null));
}

// Blocking handoff.
for (let i = 0; i < 20; i++) {
    class Thing {
        #secret = i;
        process() { return this.#secret; }
    }
    const lock = new Lock(), cond = new Condition();
    const mailbox = { ready: false, payload: null };

    const consumer = new Thread(() => {
        let received;
        lock.hold(() => {
            while (!mailbox.ready)
                cond.wait(lock);
            received = mailbox.payload;
        });
        return received.process();
    });

    lock.hold(() => { mailbox.payload = new Thing; mailbox.ready = true; cond.notify(); });
    shouldBe(consumer.join(), i);
}

// Live progress. The thread goes on only when the main thread's timer has seen how far it is.
asyncTest(async () => {
    const files = Array.from({ length: 5 }, () => new Latch);
    const progress = { done: 0, total: files.length };
    const t = new Thread(() => {
        for (const f of files) {
            f.wait();
            Atomics.add(progress, "done", 1);
        }
    });

    (function tick() {
        const { done } = progress;
        if (done === progress.total)
            return;
        files[done].open();
        setTimeout(tick, 1);
    })();
    await t.asyncJoin();
    shouldBe(progress.done, 5);
});
