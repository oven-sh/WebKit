//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");
load("./resources/inline-caches.js", "caller relative");

// A thread remembers joined keys until the next collection.

const wide = $vm.make16BitStringIfPossible, long = "long".repeat(30);
const keptAtom = { [wide("on_too long to become an 8-bit copy")]: 0 };
const makers = [() => "", () => "a", i => "n" + i % 200, () => wide("narrow"), () => "too long to become an 8-bit copy", () => "\u2603", () => long, i => long.slice(i % 4, 40), i => long + i % 3];
const put = (o, a, value) => o["on_" + a] = value, has = (o, a, b) => a + b in o, get = (o, a, b, c) => o[a + b + c];
const isSame = (o, a, other) => { const key = "" + a + ""; return o[key], key === other; };
[put, has, get, isSame].forEach(f => noInline(f));

// Both threads resolve these ropes.
const parts = Array.from({ length: 2 * testLoopCount }, (_, i) => makers[i % makers.length](i));
inParallel(2, () => parts.forEach((shared, i) => {
    const part = i & 1 ? shared : makers[i % makers.length](i), o = { };
    put(o, part, i);
    shouldBe(Object.keys(o)[0], ["on_", part].join(""));
    shouldBe(get(o, "on", "_", part), i);
    shouldBe(get(o, "_", "on", part), undefined);
    assert(has(o, "on_", part) && !has(o, "off_", part) && isSame(o, part, Object.keys({ [part]: 0 })[0]), part);
    if (i % 1000 === 999)
        edenGC();
}));

// In optimized code such a key is an atom, so a cache knows it.
if (tier >= 2)
    new Thread(() => check(`o["on_" + k]`, { base: () => ({ on_click: 1 }), key: "click", before: 1, change: o => delete o.on_click, after: undefined })).join();

// A string that is a key only on another path stays a rope.
function grow(o, text, isKey) {
    const longer = text + "!";
    return isKey ? o[longer] : longer;
}
noInline(grow);
for (let i = 0; i < testLoopCount; ++i) {
    grow(keptAtom, "key", true);
    assert(isRope(grow(keptAtom, long, false)));
}
