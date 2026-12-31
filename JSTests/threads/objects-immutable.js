//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--keepDenseArraysDense=1")
load("./resources/harness.js", "caller relative");
load("./resources/lockstep.js", "caller relative");

// A store either comes before the property becomes immutable or has no effect.
for (const lock of [o => $vm.makePropertiesImmutable(o), o => $vm.makePropertiesImmutable(o, ["x"])]) {
    const objects = Array.from({ length: 500 }, () => ({ x: 0 }));
    const [lockedValues] = inLockstep(3, objects, (object, thread) => {
        if (!thread)
            return lock(object).x;
        for (let i = 1; i < 30; ++i) {
            object.x = i;
            object[`t${thread}_${i & 3}`] = i;
        }
    });
    objects.forEach((object, i) => shouldBe(object.x, lockedValues[i]));
    fullGC();
}

// An array that is frozen in place becomes a prototype while a store to it moves its elements.
{
    const arrays = Array.from({ length: 1000 }, (_, i) => Object.freeze([i, i + 1]));
    inLockstep(4, arrays, (array, thread) => {
        if (thread & 1)
            assert(!Reflect.set(array, "name", 1));
        else
            shouldBe(Object.create(array)[1], array[0] + 1);
        assert(Object.isFrozen(array));
    });
}

// A structure is marked pristine while other threads make, and cache, a transition from it that shadows the prototype.
{
    const cases = Array.from({ length: 500 }, (_, i) => ({
        prototype: $vm.makePropertiesImmutable({ __proto__: null, method() { } }),
        shadow: Function("o", `o.method = 1; return o; // ${i}`),
        delay: i % 100,
        isMarked: false,
    }));
    inLockstep(3, cases, (item, thread) => {
        if (!thread) {
            for (let i = 0; i < item.delay * 30; ++i) { }
            $vm.tryMarkPristine(Object.create(item.prototype));
            Atomics.store(item, "isMarked", true);
        }
        while (!Atomics.load(item, "isMarked"))
            item.shadow(Object.create(item.prototype));
        const object = item.shadow(Object.create(item.prototype));
        shouldBe(object.method, 1);
        assert(!$vm.isPristine(object));
    });
}
