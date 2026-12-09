//@ requireOptions("--exposeCustomSettersOnGlobalObjectForTesting=true")

// An accessor that a variable access reaches on the global object gets globalThis as its receiver,
// in each tier and on each path: own and inherited, JavaScript and native, read and write.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(message + ": expected " + String(expected) + " but got " + String(actual));
}

// The number of accesses of each kind whose receiver is not the expected one.
var wrong = {};
function count(name, receiver, expected) {
    wrong[name] ??= 0;
    if (receiver !== expected)
        wrong[name]++;
}

// What the strict accessors below count against. A variable access sets no receiver, so globalThis is expected.
var expectedReceiver = globalThis;
var kindPrefix = "";

function accessor(name) {
    return {
        get() { "use strict"; count(kindPrefix + name + " get", this, expectedReceiver); return 1; },
        set(value) { "use strict"; count(kindPrefix + name + " set", this, expectedReceiver); },
        configurable: true,
    };
}

Object.defineProperty(globalThis, "own", accessor("own"));
Object.defineProperty(Object.prototype, "inherited", accessor("inherited"));
Object.defineProperty(globalThis, "sloppyAccessor", {
    get() { count("sloppy get", this, globalThis); return 1; },
    set(value) { count("sloppy set", this, globalThis); },
    configurable: true,
});
Object.defineProperty(globalThis, "nativeGetter", { get: Object.getOwnPropertyDescriptor(Object.prototype, "__proto__").get, configurable: true });
Object.defineProperty(globalThis, "returnsReceiver", { get: Object.getOwnPropertyDescriptor(Array, Symbol.species).get, configurable: true });

// testCustomAccessorSetter is a custom accessor of the shell's global object. Its setter stops the shell unless its
// receiver is the proxy of the global object, and stores the value as _testCustomAccessorSetter.
function sloppy(i) {
    own + inherited + sloppyAccessor;
    own = inherited = sloppyAccessor = i;
    count("native getter", nativeGetter, Object.getPrototypeOf(globalThis));
    count("getter that returns its receiver", returnsReceiver, globalThis);
    typeof own;
    with ({}) {
        own;
        own = i;
    }
    testCustomAccessorSetter = i;
    count("custom accessor, sloppy store", _testCustomAccessorSetter, i);
}
noInline(sloppy);

function strict(i) {
    "use strict";
    own + inherited + sloppyAccessor;
    own = inherited = sloppyAccessor = i;
    testCustomAccessorSetter = -i;
    count("custom accessor, strict store", _testCustomAccessorSetter, -i);
}
noInline(strict);

// A function that is called as a variable still gets undefined, not the global object and not globalThis.
function strictCallee() { "use strict"; return this; }
function sloppyCallee() { return this; }
function calls() {
    shouldBe(strictCallee(), undefined, "this of a strict function called as a variable");
    shouldBe(sloppyCallee(), globalThis, "this of a sloppy function called as a variable");
}
noInline(calls);

for (var i = 0; i < testLoopCount; i++) {
    sloppy(i);
    strict(i);
    calls();
}

// The global object gets a new structure between the accesses, so their inline caches see many structures.
function manyStructures() {
    own + inherited;
    own = inherited = 0;
}
noInline(manyStructures);

for (var i = 0; i < testLoopCount; i++) {
    if (!(i % 64))
        globalThis["added" + i] = i;
    manyStructures();
}

// A strict method that is called as a variable has no this value, and its `super.x` hands that on as the receiver.
// The accessor that it reaches on the global object gets undefined in each tier, as it did before.
var home = {
    __proto__: globalThis,
    superGet() { "use strict"; return super.own; },
    superSet(value) { "use strict"; super.own = value; },
    superGetByValue(key) { "use strict"; return super[key]; },
};
var superGet = home.superGet;
var superSet = home.superSet;
var superGetByValue = home.superGetByValue;
noInline(superGet);
noInline(superSet);
noInline(superGetByValue);

expectedReceiver = undefined;
kindPrefix = "super, ";
for (var i = 0; i < testLoopCount; i++) {
    superGet();
    superSet(i);
    superGetByValue("own");
}

// A program that is only assignments of JSON takes a path of its own in the interpreter.
expectedReceiver = globalThis;
kindPrefix = "JSONP, ";
Object.defineProperty(globalThis, "holder", { get() { "use strict"; count("JSONP, holder get", this, globalThis); return { }; }, configurable: true });
$.evalScript(`own = {"a": 1}`);
$.evalScript(`inherited = {"a": 1}`);
$.evalScript(`holder.a = {"a": 1}`);

var kinds = Object.keys(wrong).sort();
shouldBe(kinds.join(), [
    "JSONP, holder get", "JSONP, inherited set", "JSONP, own set",
    "custom accessor, sloppy store", "custom accessor, strict store",
    "getter that returns its receiver", "inherited get", "inherited set", "native getter", "own get", "own set",
    "sloppy get", "sloppy set", "super, own get", "super, own set",
].join(), "the kinds of access");
for (var kind of kinds)
    shouldBe(wrong[kind], 0, kind);
