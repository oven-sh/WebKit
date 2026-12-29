//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useGC=0")
load("./resources/harness.js", "caller relative");

// Only the first new prototype of a restricted object waits for the other threads.
new Thread(() => { }).join();
const object = Thread.restrict({ a: 1 }), prototypes = [{ }, { }];
Object.setPrototypeOf(object, prototypes[1]);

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
