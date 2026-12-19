//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Two sets are read in both orders while they, and their own properties, change.
const sets = [new Set(["both", 0]), new Set(["both", 1])];
inParallel(6, thread => {
    const mine = thread % 2;
    const a = sets[mine];
    const b = sets[1 - mine];
    if (thread < 2) {
        for (let i = 2; i < 10000; ++i) {
            a.add(i + 20);
            a.delete(i);
            a["p" + (i + 100)] = i;
            delete a["p" + i];
        }
        return;
    }
    const summary = set => [set.has("both"), set.has(mine), set.has(1 - mine)].join();
    for (let i = 0; i < 400; ++i) {
        shouldBe(summary(a.union(b)), "true,true,true");
        shouldBe(summary(a.intersection(b)), "true,false,false");
        shouldBe(summary(a.difference(b)), "false,true,false");
        shouldBe(summary(a.symmetricDifference(b)), "false,true,true");
        assert(!a.isSubsetOf(b) && !a.isSupersetOf(b) && !a.isDisjointFrom(b));
        assert(a.isSubsetOf(a) && a.isSupersetOf(a));
        shouldBe(a.symmetricDifference(a).size, 0);
    }
});
