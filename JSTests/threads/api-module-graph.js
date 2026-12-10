//@ requireOptions("--useJSThreads=1", "-m")
import * as namespace from "./resources/api-module.js";
import { Foo, singleton, count, increment } from "./resources/api-module.js";
load("./resources/harness.js", "caller relative");

asyncTestStart(1);

// A thread sees the imports, which stay live.
assert(new Thread(() => singleton instanceof Foo && new Foo).join() instanceof Foo);
shouldBe(new Thread(increment).join(), 1);
shouldBe(count, 1);
increment();
shouldBe(new Thread(() => count + namespace.count).join(), 4);
shouldBe(new Thread(() => import.meta).join(), import.meta);

// Nothing is evaluated again for it.
for (const imported of await Promise.all(Array.from({ length: 4 }, () => new Thread(() => import("./resources/api-module.js")).asyncJoin())))
    shouldBe(imported, namespace);
shouldBe(evaluations, 1);
shouldBe(Thread.current.id, 0);

asyncTestPassed();
