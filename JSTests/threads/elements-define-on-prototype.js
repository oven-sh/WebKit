//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// The first read-only element or indexed accessor of a prototype stops the other threads. A straggler holds that up, and what
// another thread does to the object meanwhile has to come entirely before or after the definition.

function describeElements(object) {
    return JSON.stringify([1, 10, "length"].map(key => Object.getOwnPropertyDescriptor(object, key)));
}

const realmOfSerialRuns = createGlobalObject();
function makePrototype(realm, source) {
    return realm.eval(`Object.getPrototypeOf(Object.create(${source}))`);
}

function test(source, define, interfere) {
    const expected = [true, false].map(definesFirst => {
        const object = makePrototype(realmOfSerialRuns, source);
        const results = definesFirst ? [define(object), interfere(object)] : [interfere(object), define(object)].reverse();
        return results + describeElements(object);
    });

    const object = makePrototype(createGlobalObject(), source);
    const isStraggling = new Int32Array(new SharedArrayBuffer(4));
    const straggler = new Thread($vm.waitWithoutStopping, isStraggling);
    while (!Atomics.load(isStraggling, 0)) { }
    const started = new Latch;
    const definer = new Thread(() => {
        started.open();
        return define(object);
    });
    started.wait();
    // Nothing shows that the definer has begun to wait. If it has not, this is one of the serial runs.
    sleepSeconds(0.01);
    const resultOfInterference = interfere(object);
    Atomics.store(isStraggling, 0, 0);
    straggler.join();

    const actual = [definer.join(), resultOfInterference] + describeElements(object);
    assert(expected.includes(actual), `${source}: ${define} against ${interfere} gave ${actual}`);
}

test("[1, 2, 3]", object => Reflect.defineProperty(object, 10, { get() { } }), object => Reflect.defineProperty(object, "length", { writable: false }) && object.length);

for (const source of ["[1, 2]", "(function (a, b) { return arguments; })(1, 2)", "(function (a, b) { () => b; return arguments; })(1, 2)"]) {
    test(source, object => Reflect.defineProperty(object, 1, { writable: false }), object => Reflect.set(object, 1, 9));
    test(source, object => Reflect.defineProperty(object, 1, { value: 5, writable: false }), object => delete object[1]);
    test(source, object => Reflect.defineProperty(object, 1, { get() { } }), object => delete object[1]);
}
