//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--contendedWritesToStripeMap=1", "--pauseFactorAfterSettlingMap=1000000000")
load("./resources/harness.js", "caller relative");

const canStripe = !!(jscOptions().useJSThreadsJIT && jscOptions().useJIT);
new Thread(() => { }).join();

// Tables can share their record of contention, so this uses only one. Any other first write would find no storage to stripe, and begin a pause.
const map = new Map;
map.getOrInsertComputed(0, () => 0);
const isStripedByWrite = () => (map.delete(-1), $vm.isStriped(map));
for (let key = 0; key < 30000; ++key)
    map.set(key, key);
shouldBe(isStripedByWrite(), canStripe);

// An iterator settles it. The pause lasts while it has its entries.
shouldBe([...map.keys()].length, 30000);
shouldBe(isStripedByWrite(), false);
map.clear();
map.set(1, 1);
shouldBe(isStripedByWrite(), canStripe);

// For a small table the fixed costs are what matters.
map.clear();
map.set(2, 2);
shouldBe(isStripedByWrite(), false);
shouldBe([...map].join(), "2,2");
