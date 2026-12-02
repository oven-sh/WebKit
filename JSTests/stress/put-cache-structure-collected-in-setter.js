// A store that misses its inline cache calls a setter. The setter gives its receiver a Structure that has no link to
// the one it had, and a collection runs. Only the slow path of the store still knows the Structure from before it, and
// it hands that Structure to the cache when the setter is back.
//
// The collector scans stacks and registers for pointers, and a Structure* is a StructureID plus structureIDBase. Where
// the slow path kept the ID alone, the Structure is freed in the setter, the cache is built from it, and its
// StructureID names whichever Structure takes the cell next. A store to an object of that Structure then calls the
// setter, which the object does not have, and defines no own property.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected}, got ${actual}`);
}

// The last five entries of the list describe the Structure that the object has now. The first of them is its StructureID.
function structureID(object) {
    const list = $vm.getStructureTransitionList(object);
    return list[list.length - 5];
}

const descriptor = { value: 0, writable: true, enumerable: true, configurable: true };
let collectInSetter = false;
let setterCalls = 0;
let name = 0;

// A change of prototype pins the new Structure, and a pinned Structure has no link to the one in front of it
// (Structure::pin() clears it). The setter stays where it is, so the store stays cacheable.
function onSetField(value) {
    ++setterCalls;
    if (!collectInSetter)
        return;
    Object.setPrototypeOf(this, inheritsSetter);
    fullGC();
}

const withSetter = { };
Object.defineProperty(withSetter, "field", { set: onSetField, enumerable: true, configurable: true });
const inheritsSetter = Object.create(withSetter);
const withoutSetter = { };

function objectWithInheritedSetter() {
    return Object.create(withSetter);
}

function objectWithOwnSetter() {
    const object = { };
    Object.defineProperty(object, "field", { set: onSetField, enumerable: true, configurable: true });
    return object;
}

// A function of its own has a cache of its own.
function makeStore() {
    const store = (0, eval)(`(function store${name++}(object, key, value) { "use strict"; object[key] = value; })`);
    noInline(store);
    return store;
}

function attempt(makeObject) {
    const store = makeStore();

    collectInSetter = false;
    for (let i = 0; i < testLoopCount; ++i)
        store(makeObject(), "field", i);

    // The receiver gets a property of its own. defineProperty() leaves no cache that names the transition, so only the
    // receiver holds the Structure that it makes.
    const receiver = makeObject();
    Object.defineProperty(receiver, "receiver" + name, descriptor);
    const idBeforeStore = structureID(receiver);

    const callsBeforeStore = setterCalls;
    collectInSetter = true;
    store(receiver, "field", 1);
    collectInSetter = false;
    shouldBe(setterCalls, callsBeforeStore + 1, "calls of the setter of the receiver");
    shouldBe(Object.getPrototypeOf(receiver), inheritsSetter, "the prototype that the setter gave the receiver");

    // Nothing holds the Structure from before that store now. Where it was freed, one of these objects takes its cell,
    // and with the cell its StructureID. They stay alive, so that no two of them share a cell.
    const objects = [];
    for (let i = 0; i < 2000; ++i) {
        const object = Object.create(withoutSetter);
        Object.defineProperty(object, "object" + name + "x" + i, descriptor);
        objects.push(object);
        if (structureID(object) !== idBeforeStore)
            continue;

        const callsBefore = setterCalls;
        store(object, "field", 7);
        shouldBe(setterCalls, callsBefore, `object ${i}: calls of a setter that the object does not have`);
        shouldBe(Object.hasOwn(object, "field"), true, `object ${i}: the object has the property`);
        shouldBe(object["field"], 7, `object ${i}: the value of the property`);
        return;
    }
}

// The Structure of an empty object with this prototype is made here, not inside an attempt.
Object.create(withoutSetter);

// Whether the Structure is freed depends on the words that the frames of an attempt leave on the stack, so each kind of
// receiver gets four attempts. On an engine that holds the Structure, every attempt passes.
for (let i = 0; i < 4; ++i) {
    attempt(objectWithInheritedSetter);
    attempt(objectWithOwnSetter);
}
