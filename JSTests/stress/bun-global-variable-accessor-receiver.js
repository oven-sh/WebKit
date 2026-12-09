// An accessor that a variable access reaches on the global object gets globalThis as its receiver,
// in each tier and on each path: own and inherited, JavaScript and native, read and write.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(message + ": expected " + String(expected) + " but got " + String(actual));
}

var wrong = {};
function count(name, receiver) {
    wrong[name] ??= 0;
    if (receiver !== globalThis)
        wrong[name]++;
}

function accessor(name) {
    return {
        get() { "use strict"; count(name + " get", this); return 1; },
        set(value) { "use strict"; count(name + " set", this); },
        configurable: true,
    };
}

Object.defineProperty(globalThis, "own", accessor("own"));
Object.defineProperty(Object.prototype, "inherited", accessor("inherited"));
Object.defineProperty(globalThis, "sloppyAccessor", {
    get() { count("sloppy get", this); return 1; },
    set(value) { count("sloppy set", this); },
    configurable: true,
});
Object.defineProperty(globalThis, "nativeGetter", { get: Object.getOwnPropertyDescriptor(Object.prototype, "__proto__").get, configurable: true });
Object.defineProperty(globalThis, "returnsReceiver", { get: Object.getOwnPropertyDescriptor(Array, Symbol.species).get, configurable: true });

function sloppy(i) {
    own + inherited + sloppyAccessor;
    own = inherited = sloppyAccessor = i;
    count("native getter", nativeGetter === Object.getPrototypeOf(globalThis) ? globalThis : nativeGetter);
    count("getter that returns its receiver", returnsReceiver);
    typeof own;
    with ({}) {
        own;
        own = i;
    }
}
noInline(sloppy);

function strict(i) {
    "use strict";
    own + inherited + sloppyAccessor;
    own = inherited = sloppyAccessor = i;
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

// A program that is one assignment of JSON takes a path of its own in the interpreter.
$.evalScript(`own = {"a": 1}`);
$.evalScript(`inherited = {"a": 1}`);

var kinds = Object.keys(wrong);
shouldBe(kinds.length, 8, "the number of kinds of access");
for (var kind of kinds)
    shouldBe(wrong[kind], 0, kind);
