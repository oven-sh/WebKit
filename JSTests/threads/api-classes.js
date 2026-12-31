//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

function shouldBeHidden(holder, name, configurable = true) {
    const descriptor = Object.getOwnPropertyDescriptor(holder, name);
    assert(descriptor && descriptor.configurable === configurable && !descriptor.enumerable, name);
    return descriptor;
}

const members = {
    Thread: ["join", "asyncJoin", "id"],
    Lock: ["hold", "asyncHold"],
    Condition: ["wait", "asyncWait", "notify", "notifyAll"],
    ThreadLocal: ["value"],
};

for (const [name, names] of Object.entries(members)) {
    const constructor = shouldBeHidden(globalThis, name).value;
    shouldBe(constructor.name, name);
    shouldBe(constructor.length, name === "Thread" ? 1 : 0);
    shouldBe(constructor.prototype.constructor, constructor);
    shouldBe(Object.getPrototypeOf(constructor.prototype), Object.prototype);
    shouldThrow(() => constructor(() => {}), TypeError);
    shouldBe(Object.getOwnPropertyNames(constructor.prototype).sort().join(), ["constructor", ...names].sort().join());

    const instance = new constructor(() => {});
    shouldBe(String(instance), `[object ${name}]`);
    shouldBe(Reflect.ownKeys(instance).length, 0);

    class Derived extends constructor {
        field = 1;
    }
    const derived = new Derived(() => {});
    assert(derived instanceof Derived && derived instanceof constructor);
    shouldBe(derived.field, 1);

    for (const member of names) {
        const { value, get, set } = shouldBeHidden(constructor.prototype, member, member !== "value");
        for (const func of [value, get, set].filter(Boolean)) {
            for (const receiver of [undefined, 1, {}, constructor.prototype, Object.create(instance), new Proxy(instance, {})])
                shouldThrow(() => func.call(receiver, () => {}), TypeError);
        }
    }
}

shouldBeHidden(Thread, "current");
shouldBeHidden(Thread, "restrict");

shouldBeHidden(globalThis, "ConcurrentAccessError");
shouldBe(Object.getPrototypeOf(ConcurrentAccessError), Error);
for (const error of [new ConcurrentAccessError("m", { cause: 1 }), ConcurrentAccessError("m", { cause: 1 }), new (class extends ConcurrentAccessError {})("m", { cause: 1 })]) {
    assert(error instanceof ConcurrentAccessError && error instanceof Error && Error.isError(error));
    shouldBe(String(error), "ConcurrentAccessError: m");
    shouldBe(error.cause, 1);
}

// Another realm has classes of its own for the same threads.
{
    const other = createGlobalObject();
    assert(other.Thread !== Thread);
    const lock = new other.Lock;
    const thread = new other.Thread(() => Lock.prototype.hold.call(lock, () => other.Thread.current));
    shouldBe(Thread.prototype.join.call(thread), thread);

    // Its Thread.current is never an object of this realm.
    const currentInOther = () => {
        const { current } = other.Thread;
        fullGC();
        shouldBe(other.Thread.current, current);
        assert(current instanceof other.Thread && Thread.current instanceof Thread);
        shouldBe(current.id, Thread.current.id);
        return current;
    };
    for (const current of [currentInOther(), new Thread(currentInOther).join(), new Thread(currentInOther).join()])
        shouldThrow(() => current.join(), other.Error);
}
