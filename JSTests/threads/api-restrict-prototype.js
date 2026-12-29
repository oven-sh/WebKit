//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useGC=0")
load("./resources/harness.js", "caller relative");

// A restricted object gets a new prototype without waiting for the other threads.
new Thread(() => { }).join();
const object = Thread.restrict({ a: 1 }), prototypes = [{ }, { }];

const state = new Int32Array(new SharedArrayBuffer(4));
const other = new Thread(() => $vm.waitWithoutStopping(state));
while (!Atomics.load(state, 0))
    Atomics.wait(state, 0, 0, 1);
for (let i = 0; i < 4; ++i)
    Object.setPrototypeOf(object, prototypes[i & 1]);
Atomics.store(state, 0, 0);
other.join();
shouldBe(Object.getPrototypeOf(object), prototypes[1]);
shouldBe(Reflect.ownKeys(object).join(), "a");
