//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// Detaching a buffer stops all threads. So the count in it ends where the sort has polled.
const texts = length => Array.from({ length: 16 }, (_, index) => "x".repeat(length) + (99 - index));
const short = texts(1), long = texts(1 << 20);
new ArrayBuffer(4).transfer();

for (let attempt = 0; ; ++attempt) {
    const count = new Int32Array(new ArrayBuffer(4));
    const sort = optimized("a, count", "a.sort((x, y) => (++count[0], x < y ? -1 : 1));", func => func(short.slice(), count));
    count[0] = 0;
    sort(long.slice(), count);
    const comparisons = Atomics.exchange(count, 0, 0);
    const stopper = new Thread(() => {
        while (!Atomics.load(count, 0)) { }
        return new Int32Array(count.buffer.transfer())[0];
    });
    while (count.length)
        sort(long.slice(), count);
    if (stopper.join() % comparisons)
        break;
    assert(attempt < 10, "the sort is only stopped at its end");
}
