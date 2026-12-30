//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--osrExitCountForReoptimization=4", *NO_CJIT_OPTIONS, *WARM_OPTIONS)
//@ run("dfg", "-e", "globalThis.requiredTier=2")
//@ run("ftl", "--useFTLJIT=1", "-e", "globalThis.requiredTier=3") if $isFTLPlatform
load("./resources/meetings.js", "caller relative");

// The structure of a new object is proven, so constant folding needs no profile. It has to stop if another thread keeps changing that.
const box = { object: { k: 1 } }, report = new Int32Array(3);
class Stamp extends function (o) { return o; } { #field = 1; }

wordsOfMeeting[patience] = 2000;
const changer = new Thread(() => {
    for (let state; (state = Atomics.load(wordsOfMeeting, request)) !== 2;) {
        if (state) {
            box.object.added = 1;
            Atomics.store(wordsOfMeeting, request, 0);
        }
    }
});

// Changes the object at each place until the code no longer exits there. The last comes first, since an exit at an earlier one can end the proof.
function settle(make, expression) {
    const site = new Function(`
        report[0] = currentTier();
        const o = ${make}, result = ${expression};
        report[1] = currentTier();
        return result;`);
    noInline(site);
    const placesLeftAfter = place => {
        shouldReachTier(expression, () => (site(), report[0]));
        wordsOfMeeting[countdown] = place;
        const result = site(), placesLeft = Atomics.exchange(wordsOfMeeting, countdown, 0);
        while (Atomics.load(wordsOfMeeting, request)) { }
        assert(result, `${expression} with the change at place ${place}`);
        return placesLeft;
    };
    noDFG(placesLeftAfter);
    for (let place = 1000 - placesLeftAfter(1000); place; --place) {
        while (placesLeftAfter(place), report[1] < requiredTier)
            assert(reoptimizationRetryCount(site) <= 4, `${expression} keeps exiting`);
    }
    assert(reoptimizationRetryCount(site), `${expression} has never exited`);
    return site;
}
noDFG(settle);

function Point() { this.k = 1; }
Point.prototype.method = () => 1;
function makeEither() {
    const o = new Point;
    if (report[2] ^= 1)
        o.other = 1;
    o.last = 1;
    return box.object = o;
}
noInline(makeEither);
function makeEitherWithoutRoom() {
    const o = new Point;
    if (report[2] ^= 1)
        o.other = 1;
    else
        o.another = 1;
    o.a = o.b = o.c = o.d = 1;
    return box.object = o;
}
noInline(makeEitherWithoutRoom);
const readBoth = o => readK(o) + readK({ k: 2, a: 1, b: 1, c: 1, d: 1, e: 1, f: 1, g: 1, h: 1, i: 1, j: 1, l: 1, m: 1, n: 1 });
const callMethod = o => o.method(), readK = o => o.k;

try {
    for (const expression of ["o.x = 1", "o.k = 2", "o.k", "readK(o)", "new Stamp(o)", "Object.getPrototypeOf(o)", "Object.hasOwn(o, 'k')"])
        settle("box.object = { k: 1 }", expression);

    for (let i = 0; i < 2; ++i)
        makeEither().added = 1;
    settle("makeEither()", "(o.method(), o.x = 1)");
    settle("makeEither()", "(o.method(), o.last)");

    if (requiredTier === 3) {
        // A site that has exited in its own code before it is inlined.
        (function exitInOwnCode() {
            noDFG(exitInOwnCode);
            for (let i = 0; i < 2000; ++i)
                callMethod(i < 1000 ? new Point : makeEither());
        })();
        assert(reoptimizationRetryCount(callMethod));
        settle("box.object = new Point", "callMethod(o)");

        // Another caller still folds the site, and so allocates nothing.
        const readNew = k => readK({ k }) - k + currentTier();
        noInline(readNew);
        shouldReachTier("readNew", () => readNew(1));
        const before = $vm.heapTotalBytesAllocated();
        for (let i = 0; i < 50000; ++i)
            readNew(i);
        assert($vm.heapTotalBytesAllocated() - before < 400000, "allocates");

        // So does another copy behind the same call. The object that it does not allocate has 128 bytes.
        const site = settle("box.object = { k: 1 }", "readBoth(o)"), beforeBoth = $vm.heapTotalBytesAllocated();
        for (let i = 0; i < 20000; ++i)
            site();
        assert($vm.heapTotalBytesAllocated() - beforeBoth < 20000 * 100, "allocates for the other copy");

        for (let i = 0; i < 2; ++i)
            makeEitherWithoutRoom().added = 1;
        settle("makeEitherWithoutRoom()", "(o.method(), o.x = 1)");
    }
} finally {
    Atomics.store(wordsOfMeeting, request, 2);
    changer.join();
}
