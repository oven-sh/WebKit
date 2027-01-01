//@ requireOptions("--useDollarVM=1")

// A site whose joined keys keep being new atoms looks them up by their characters. It has to find whatever a lookup
// with the atom finds.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(message + ": expected " + String(expected) + " but got " + String(actual));
}

const long = "x".repeat(100);
const tooLongForTheStack = "y".repeat(3000);

const dictionary = { };
for (let i = 0; i < 1000; ++i)
    dictionary["name" + i] = i;
for (let i = 0; i < 1000; i += 5)
    delete dictionary["name" + i];

class Accessors {
    get accessor() { return this.field; }
    #hidden = 1;
    field = 2;
}

function makePolyProto() {
    function C() { this.own = 1; }
    C.prototype.inherited = 2;
    return new C;
}
for (let i = 0; i < 50; ++i)
    makePolyProto();

// Each is [() => base, the two parts of the key, the value, whether it is "in", whether it is own].
const absent = [undefined, false, false];
const cases = [
    [() => ({ own: 1 }), "o", "wn", 1, true, true],
    [() => ({ own: undefined }), "o", "wn", undefined, true, true],
    [() => ({ own: 1 }), "", "own", 1, true, true],
    [() => ({ own: 1 }), "own", "", 1, true, true],
    [() => ({ "": 1 }), "", "", 1, true, true],
    [() => ({ own: 1 }), $vm.make16BitStringIfPossible("ow"), "n", 1, true, true],
    [() => ({ "\u3042\u3044": 1 }), "\u3042", "\u3044", 1, true, true],
    [() => ({ "\u3042\u3044": 1 }), "\u3042", "\u3046", ...absent],
    [() => ({ [long + "a"]: 1 }), long, "a", 1, true, true],
    [() => ({ [long + "a"]: 1 }), long, "b", ...absent],
    [() => ({ [tooLongForTheStack + "a"]: 1 }), tooLongForTheStack, "a", 1, true, true],
    [() => ({ [tooLongForTheStack + "a"]: 1 }), tooLongForTheStack, "b", ...absent],
    [() => ({ }), "to", "String", Object.prototype.toString, true, false],
    [() => ({ }), "__pro", "to__", Object.prototype, true, false],
    [() => Object.create(null), "to", "String", ...absent],
    [() => Object.freeze({ own: 1 }), "o", "wn", 1, true, true],
    [() => Object.create(Object.create({ inherited: 1 })), "inher", "ited", 1, true, false],
    [makePolyProto, "inher", "ited", 2, true, false],
    [() => new Accessors, "acce", "ssor", 2, true, false],
    [() => new Accessors, "#hid", "den", ...absent],
    [() => ({ [Symbol("symbol")]: 1, [Symbol.for("symbol")]: 2 }), "sym", "bol", ...absent],
    [() => ({ 12: 1 }), "1", "2", 1, true, true],
    [() => Object.create({ 12: 1 }), "1", "2", 1, true, false],
    [() => ({ 4294967294: 1 }), "42949", "67294", 1, true, true],
    [() => ({ 4294967295: 1 }), "42949", "67295", 1, true, true],
    [() => [1, 2], "len", "gth", 2, true, true],
    [() => Object.create([1, 2]), "len", "gth", 2, true, false],
    [() => function named() { }, "na", "me", "named", true, true],
    [() => new String("ab"), "len", "gth", 2, true, true],
    [() => Object.setPrototypeOf(new Int8Array(2), { "1.5": 1 }), "1.", "5", ...absent],
    [() => new Proxy({ }, { get: (_, key) => key, has: () => true }), "trap", "ped", "trapped", true, false],
    [() => Object.create(new Proxy({ }, { get: (_, key) => key, has: () => true })), "trap", "ped", "trapped", true, false],
    [() => $vm.createStaticCustomValue(), "testStaticValue", "ReadOnly", undefined, true, true],
];
for (let i = 0; i < 40; ++i)
    cases.push([() => dictionary, "name", String(i), ...(i % 5 ? [i, true, true] : absent)]);

function get(object, a, b) { return object[a + b]; }
function has(object, a, b) { return (a + b) in object; }
function hasOwn(object, a, b) { return Object.prototype.hasOwnProperty.call(object, a + b); }
function get3(object, a, b, c) { return object[a + b + c]; }
function getFromEach(objects, a, b) {
    const key = a + b;
    let count = 0;
    for (let i = 0; i < objects.length; ++i) {
        if (objects[i][key])
            ++count;
    }
    return count;
}
function getAroundCall(object, a, b, callback) {
    const key = a + b;
    const before = object[key];
    callback(object, a, b);
    return object[key] - (before | 0);
}
function add(object, a, b) { object[a + b] = 1; }
function doNothing() { }
for (const f of [get, has, hasOwn, get3, getFromEach, getAroundCall, add, doNothing])
    noInline(f);

const plain = { a: 1 };
const objects = [{ a: 1 }, { b: 1 }, { c: 1 }, { d: 1 }, { e: 1 }, { f: 1 }, { last: 1 }];
for (let i = 0; i < testLoopCount + 3000; ++i) {
    const id = String(i);
    shouldBe(get(plain, "get", id), undefined, "get");
    shouldBe(has(plain, "has", id), false, "in");
    shouldBe(hasOwn(plain, "hasOwn", id), false, "hasOwnProperty");
    shouldBe(get3(plain, "get", id, "!"), undefined, "get3");
    shouldBe(getFromEach(objects, "each", id), 0, "getFromEach");
    getAroundCall({ }, "around", id, doNothing);
    if (i % 16)
        continue;

    const [makeBase, a, b, value, isIn, isOwn] = cases[i / 16 % cases.length];
    shouldBe(get(makeBase(), a, b), value, a + b);
    shouldBe(get3(makeBase(), a, b.slice(0, 1), b.slice(1)), value, a + b);
    shouldBe(has(makeBase(), a, b), isIn, a + b);
    shouldBe(hasOwn(makeBase(), a, b), isOwn, a + b);
    shouldBe(getFromEach(objects, "la", "st"), 1, "getFromEach");
    shouldBe(getAroundCall({ }, "added", id, add), 1, "getAroundCall");
}
