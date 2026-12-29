//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--useJSThreadInlineJoin=0")
load("./resources/harness.js", "caller relative");

// A Thread remembers what it has stored in the lastIndex of each RegExp. That keeps none of them alive, also while it waits for another Thread's turn to end.
// Nothing here may synchronize, because the Thread would then forget it.
const shared = { isReady: false, isOver: false, regExps: null };
const user = new Thread(() => {
    const kept = /a/g;
    const holdsObject = /a/g;
    const numberOfKept = 400;
    const many = Array.from({ length: numberOfKept }, () => new RegExp("a", "g"));
    kept.test("ba");
    holdsObject.lastIndex = { valueOf: () => 1, isAlive: true };
    many.forEach((regExp, i) => regExp.lastIndex = i);
    for (let i = 0; i < 2e5; i++)
        new RegExp("a", "g").test("ab");
    shared.regExps = [kept, holdsObject, ...many];
    shared.isReady = true;
    while (!shared.isOver) { }
    shouldBe(kept.lastIndex, 2);
    shouldBe(holdsObject.lastIndex.isAlive, true);
    many.forEach((regExp, i) => shouldBe(regExp.lastIndex, i));
});
const collector = new Thread(() => {
    fullGC();
    const before = gcHeapSize();
    while (!shared.isReady || !shared.regExps) { }
    // The other Thread does not see this before it synchronizes. So what it finds afterwards comes from what it remembers.
    for (const regExp of shared.regExps)
        regExp.lastIndex = -1;
    for (let i = 0; i < 5; i++)
        fullGC();
    const grown = gcHeapSize() - before;
    shared.isOver = true;
    return grown;
});
const grown = collector.join();
user.join();
assert(grown < 1e5, `${grown} bytes are still alive`);
