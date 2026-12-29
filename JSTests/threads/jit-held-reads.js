//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/meetings.js", "caller relative");

// A loop holds the array that it reads. A change waits for the loop, or the loop finds it: each read is as before it or as behind it, in that order.
const length = 40, from = length - 3;
const changes = [
    a => { a.length = 0; },
    a => { a.pop(); },
    a => { a.shift(); },
    a => { a.reverse(); },
    a => { a[length - 1] = "99"; },
    a => { a[length - 1] = 99.25; },
    a => { delete a[length - 1]; },
    a => { a.unshift(...new Array(200).fill(a[0])); },
    a => { Object.defineProperty(a, length - 1, { get: () => 99 }); },
];
for (const fraction of [0, 0.5]) {
    const create = () => { const a = []; for (let i = 0; i < length; ++i) a.push(i + fraction); return a; };
    for (const [index, change] of changes.entries()) {
        const before = create(), behind = create();
        change(behind);
        atEachNode(`${change} with ${fraction}`, {
            prepare() { },
            // Half of them are not this thread's own.
            make: isForMeeting => [isForMeeting && (index + 2 * fraction) & 1 ? new Thread(create).join() : create(), new Float64Array(length), length],
            use(a, log, end) { for (let i = end - 3; i < end; ++i) log[i] = a[i]; },
            change,
            check: (result, _, log) => !result && [0, 1, 2, 3].some(old => log.slice(from).every((value, i) => Object.is(value, +(i < old ? before : behind)[from + i]))),
        });
    }
}

// Another way to the array finds a new butterfly, so the held one must not be read behind that.
atEachNode("an array that grows, and an alias", {
    prepare() { },
    make() { const a = []; while (a.length < length) a.push(0.5); return [a, new Float64Array(6), [a, a, a]]; },
    use(a, log, aliases) { for (let i = 0; 2 * i < log.length; ++i) { log[2 * i] = aliases[i][0]; log[2 * i + 1] = a[0]; } },
    change(a) { a.push(...new Array(200).fill(0.5)); a[0] = 1.5; },
    check: (result, _, log) => !result && log.every((value, i) => value && !(value < log[i - 1])),
});

// Readers do not keep a writer out, and two that hold each other's arrays both go on.
function sum(a, b, end)
{
    const tier = currentTier();
    let total = 0;
    for (let i = 0; i < end; ++i)
        total += a[i] + b[i];
    shouldBe(total, end);
    return tier;
}
noInline(sum);
const lists = [0, 1].map(() => Array.from({ length: 2000 }, () => 0.5));
const warm = new Int32Array(1);
inParallel(2, id => {
    const read = () => sum(lists[id], lists[1 - id], 2000);
    try {
        shouldReachTier("sum", read);
    } finally {
        Atomics.add(warm, 0, 1);
    }
    while (Atomics.load(warm, 0) < 2) { }
    for (let i = 0; i < 300; ++i) {
        read();
        lists[id].push(0.5, 0.5);
        lists[id].pop();
    }
    shouldBe(lists[id].length, 2300);
});
