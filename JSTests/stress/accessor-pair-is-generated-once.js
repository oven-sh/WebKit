// A getter and a setter of one name are defined together, where the first of them stands. The second one was
// generated there, and once more where it stands itself: a function and a closure that nothing used.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(message + ": expected " + expected + " but got " + actual);
}

// A bytecode cache holds every function of a program. A pair under one name holds no more than the same two accessors
// under two names, which are defined one by one.
function sizeInCache(text) {
    return bytecodeCacheFor(text, "program").length;
}
const forms = {
    "a class": name => `(class { get x() { return 1; } set ${name}(value) { } })`,
    "a class, setter first": name => `(class { set x(value) { } get ${name}() { return 1; } })`,
    "a class, static": name => `(class { static get x() { return 1; } static set ${name}(value) { } })`,
    "a class with a private name": name => `(class { #field = 1; get x() { return this.#field; } set ${name}(value) { this.#field = value; } })`,
    "an object": name => `({ get x() { return 1; }, set ${name}(value) { } })`,
    "an object, setter first": name => `({ set x(value) { }, get ${name}() { return 1; } })`,
    "an object that uses super": name => `({ get x() { return super.x; }, set ${name}(value) { super.x = value; } })`,
    "an object with a method between": name => `({ get x() { return 1; }, method() { }, set ${name}(value) { } })`,
};
for (const [form, text] of Object.entries(forms)) {
    const pair = sizeInCache(text("x"));
    const apart = sizeInCache(text("y"));
    if (pair > apart)
        throw new Error(form + ": a pair of one name takes " + pair + " bytes in a bytecode cache, and " + apart + " bytes under two names");
}

// What the accessors do is as before.
{
    class Pair {
        stored = "instance";
        static stored = "static";
        get x() { return "get " + this.stored; }
        set x(value) { this.stored = value; }
        static set x(value) { this.stored = value; }
        static get x() { return "get " + this.stored; }
    }
    const pair = new Pair;
    shouldBe(pair.x, "get instance", "the getter of a class");
    pair.x = "stored";
    shouldBe(pair.x, "get stored", "the setter of a class");
    shouldBe(Pair.x, "get static", "the static getter of a class");
    Pair.x = "stored statically";
    shouldBe(Pair.x, "get stored statically", "the static setter of a class");
    const descriptor = Object.getOwnPropertyDescriptor(Pair.prototype, "x");
    shouldBe(descriptor.get.name + "," + descriptor.set.name, "get x,set x", "the names of the pair of a class");
    shouldBe(descriptor.enumerable, false, "the pair of a class is not enumerable");
}
{
    const base = {
        stored: "base",
        get x() { return "base " + this.stored; },
        set x(value) { this.stored = "base stored " + value; },
    };
    const derived = {
        __proto__: base,
        set x(value) { super.x = value + " through super"; },
        get x() { return super.x + " through super"; },
    };
    shouldBe(derived.x, "base base through super", "the getter of an object reads through super");
    derived.x = "this";
    shouldBe(derived.x, "base base stored this through super through super", "the setter of an object stores through super");
    shouldBe(Object.keys(derived).join(), "x,stored", "the pair of an object stands where its first accessor stands");
    const descriptor = Object.getOwnPropertyDescriptor(derived, "x");
    shouldBe(descriptor.get.name + "," + descriptor.set.name, "get x,set x", "the names of the pair of an object");
}
{
    class Base {
        get x() { return "base"; }
        set x(value) { this.stored = value; }
    }
    class Derived extends Base {
        get x() { return super.x + " through super"; }
        set x(value) { super.x = value + " through super"; }
    }
    const derived = new Derived;
    derived.x = "this";
    shouldBe(derived.x + "," + derived.stored, "base through super,this through super", "the pair of a derived class uses super");
}

// These are not defined as a pair: something between or behind them can replace one of them.
{
    const key = "x";
    const log = [];
    const computed = {
        get x() { return "first"; },
        [(log.push("key"), key)]: "replaced",
        set x(value) { log.push("set " + value); },
    };
    shouldBe(computed.x, undefined, "a computed key between the accessors replaces the getter");
    computed.x = "stored";
    shouldBe(log.join(), "key,set stored", "the setter behind a computed key");

    const spread = { get x() { return "first"; }, ...{ x: "spread" }, set x(value) { log.push("set " + value); } };
    shouldBe(spread.x, undefined, "a spread between the accessors replaces the getter");

    const twoGetters = { get x() { return "first"; }, set x(value) { }, get x() { return "second"; } };
    shouldBe(twoGetters.x, "second", "the second of two getters");
    shouldBe(typeof Object.getOwnPropertyDescriptor(twoGetters, "x").set, "function", "the setter between two getters");

    const value = { get x() { return "first"; }, set x(value) { }, x: "value" };
    shouldBe(value.x, "value", "a value behind the pair");

    class Replaced {
        get x() { return "first"; }
        set x(value) { }
        x() { return "method"; }
    }
    shouldBe(new Replaced().x(), "method", "a method behind the pair of a class");
}
