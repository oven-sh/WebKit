//@ skip unless $jitTests and $aot and ["x86_64", "arm64"].include?($architecture)
//@ requireOptions("--useDollarVM=1", "--thresholdForJITAfterWarmUp=100000000", "--useGC=0")
//@ run("without-threads")
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1")
load("./resources/harness.js", "caller relative");

// With threads the interpreter keeps the profiles that it keeps without.

globalThis.property = 0;
let variable = 0;
const prototype = { x: 0 };
class Box {
    constructor(value) { this.value = value; }
    get getter() { return this.value; }
}
function Other() { }
function Constructor() { }
new Other;

const heir = x => Object.create(Object.assign(prototype, { x }));
const withPrototype = prototype => Object.assign(Constructor, { prototype });
const iterable = (value, done) => ({ [Symbol.iterator]() { return this; }, next: () => ({ value, done }) });
const withProxyAsNext = iterator => Object.assign(iterator, { next: new Proxy(iterator.next, { }) });
function list() {
    const array = [];
    array.push(1, 2);
    return array;
}
function storage() {
    const array = [1, , 3];
    ensureArrayStorage(array);
    return array;
}

// Each step makes the arguments of a few calls. The first fills the caches, so a second one is seen only by the fast path.
// A null among the numbers keeps an integer from becoming a double.
function check(opcode, func, steps, expected, call = args => func.apply(args[0], args)) {
    let actual;
    for (const step of steps) {
        for (let i = 0; i < 4; ++i)
            call(step());
        actual = $vm.profilesFor(func).split("\n").findLast(line => line.startsWith(`op_${opcode} `));
    }
    shouldBe(actual?.replaceAll(" ObservedType", ""), `op_${opcode} ${expected}`);
}

function test() {
    check("add", (a, b) => a + b, [() => [2, 3]], "Result:<Int32> LHS:<Int32> RHS:<Int32>");
    check("add", (a, b) => a + b, [() => [2, 1.5, null]], "Result:<Int32> LHS:<Int32> RHS:<Number>");
    check("add", (a, b) => a + b, [() => [2, 2147483647]], "Result:<NonNegZeroDouble|Int32Overflow> LHS:<Int32> RHS:<Int32>");
    check("sub", (a, b) => a - b, [() => [2, 3]], "Result:<Int32> LHS:<Int32> RHS:<Int32>");
    check("sub", (a, b) => a - b, [() => [2, 1.5, null]], "Result:<Int32> LHS:<Int32> RHS:<Number>");
    check("sub", (a, b) => a - b, [() => [-2, 2147483647]], "Result:<NonNegZeroDouble|Int32Overflow> LHS:<> RHS:<>");
    check("mul", (a, b) => a * b, [() => [2, 3]], "Result:<Int32> LHS:<Int32> RHS:<Int32>");
    check("mul", (a, b) => a * b, [() => [2, 1.5, null]], "Result:<Int32> LHS:<Int32> RHS:<Number>");
    check("mul", (a, b) => a * b, [() => [2, 2147483647]], "Result:<NonNegZeroDouble|Int32Overflow> LHS:<> RHS:<>");
    check("add", (a, b) => a + b, [() => [1.5, 2, null]], "Result:<Int32> LHS:<Number> RHS:<Int32>");
    check("add", (a, b) => a + b, [() => [1.5, 2.25]], "Result:<Int32> LHS:<Number> RHS:<Number>");
    check("add", (a, b) => a + b, [() => ["a", 2]], "Result:<NonNumeric> LHS:<NonNumber> RHS:<Int32>");
    check("mul", (a, b) => a * b, [() => [0, -1]], "Result:<NegZeroDouble|Int32Overflow> LHS:<> RHS:<>");
    check("div", (a, b) => a / b, [() => [1, 2]], "Result:<NonNegZeroDouble|Int32Overflow> LHS:<> RHS:<>");
    check("div", (a, b) => a / b, [() => [6, 3]], "Result:<Int32> LHS:<> RHS:<>");
    check("bitand", (a, b) => a & b, [() => [1.5, 2, null]], "Result:<Int32> LHS:<Number> RHS:<Int32>");
    check("bitor", (a, b) => a | b, [() => [1.5, 2, null]], "Result:<Int32> LHS:<Number> RHS:<Int32>");
    check("bitxor", (a, b) => a ^ b, [() => [1.5, 2, null]], "Result:<Int32> LHS:<Number> RHS:<Int32>");
    check("lshift", (a, b) => a << b, [() => [1.5, 2, null]], "Result:<Int32> LHS:<Number> RHS:<Int32>");
    check("rshift", (a, b) => a >> b, [() => [1.5, 2, null]], "Result:<Int32> LHS:<Number> RHS:<Int32>");
    check("unsigned", (a, b) => a >>> b, [() => [-1, 0]], "Result:<NegZeroDouble|NonNegZeroDouble|Int32Overflow> Arg:<>");
    check("inc", a => ++a, [() => [1]], "Result:<Int32> Arg:<Int32>");
    check("dec", a => --a, [() => [1]], "Result:<Int32> Arg:<Int32>");
    check("negate", a => -a, [() => [1]], "Result:<Int32> Arg:<Int32>");
    check("negate", a => -a, [() => [1.5]], "Result:<Int32> Arg:<Number>");
    check("to_number", a => +a, [() => [1.5]], "Result:<Int32> Arg:<Number>");
    check("to_numeric", a => a++, [() => [1.5]], "Result:<Int32> Arg:<Number>");
    check("get_by_id", a => a.x, [() => [{ x: 1 }], () => [{ x: null }]], "BoolInt32|Other status Simple loads 0");
    check("get_by_id", a => a.x, [() => [heir(1)], () => [heir(null)]], "BoolInt32|Other status NoInformation");
    check("get_by_id", a => a.getter, [() => [new Box(1)], () => [new Box(null)]], "BoolInt32|Other status NoInformation");
    check("get_length", a => a.length, [() => [[1]], () => [[1, 2]]], "Int32 [CopyOnWriteArrayWithInt32, Original, Resizable] status NoInformation");
    check("get_length", a => a.length, [() => ["a"], () => ["ab"]], "Int32 [NonArray, Intercept, Resizable] status NoInformation");
    check("get_by_val", (a, b) => a[b], [() => [[1.5], 0]], "NonIntAsDouble [CopyOnWriteArrayWithDouble, Original, Resizable]");
    check("get_by_val", (a, b) => a[b], [() => [new Int8Array(1), 0]], "BoolInt32 [Int8ArrayMode, Intercept, Original, Resizable]");
    check("get_by_val", (a, b) => a[b], [() => ["a", 0]], "StringIdent [NonArray, Intercept, Resizable]");
    check("get_by_val", (a, b) => a[b], [() => [storage(), 0]], "BoolInt32 [ArrayWithArrayStorage, Original, Resizable]");
    check("put_by_val", (a, b) => a[b] = 1, [() => [list(), 0]], "[ArrayWithInt32, Original, Resizable]");
    check("put_by_val", (a, b) => a[b] = 1, [() => [list(), 2]], "[ArrayWithInt32, Hole, Original, Resizable]");
    check("put_by_val", (a, b) => a[b] = 1, [() => [list(), 1000]], "[ArrayWithInt32, OutOfBounds, Original, Resizable]");
    check("put_by_val", (a, b) => a[b] = 1, [() => [storage(), 0]], "[ArrayWithArrayStorage, Original, Resizable]");
    check("put_by_val", (a, b) => a[b] = 1, [() => [storage(), 1]], "[ArrayWithArrayStorage, Hole, Original, Resizable]");
    check("put_by_val", (a, b) => a[b] = 1, [() => [storage(), 1000]], "[ArrayWithArrayStorage, OutOfBounds, Original, Resizable]");
    check("put_by_val_direct", a => ({ 0: 1, [a]: 1 }), [() => [1]], "[NonArrayWithInt32, Hole, Resizable]");
    check("get_from_scope", () => property, [() => [property = 1], () => [property = null]], "BoolInt32|Other");
    check("get_from_scope", () => variable, [() => [variable = 1], () => [variable = null]], "BoolInt32|Other");
    class Private {
        #x;
        constructor(x) { this.#x = x; }
        static get(a) { return a.#x; }
    }
    check("get_private_name", Private.get, [() => [new Private(1)], () => [new Private(null)]], "BoolInt32|Other");
    check("get_by_id_with_this", { __proto__: prototype, get() { return super.x; } }.get, [() => [heir(1)], () => [heir(null)]], "BoolInt32|Other");
    check("call", a => a.at(0), [() => [[1]], () => [[null]]], "BoolInt32|Other [CopyOnWriteArrayWithContiguous, Original, Resizable] callees 1");
    check("call_ignore_result", a => { a.at(0); }, [() => [[1]], () => [[null]]], "[CopyOnWriteArrayWithContiguous, Original, Resizable] callees 1");
    check("tail_call", a => { "use strict"; return a.at(0); }, [() => [[1]]], "[CopyOnWriteArrayWithInt32, Original, Resizable] callees 1");
    check("construct", a => new Object(a), [() => [{ }], () => [[]]], "Final|Array callees 1");
    check("to_this", function () { return this; }, [() => [{ x: 1 }], () => [{ y: 1 }]], "Final Conflicted");
    function Created() { }
    check("create_this", Created, [() => [Box], () => [Other]], "several callees", ([target]) => Reflect.construct(Created, [], target));
    check("instanceof", (a, b) => a instanceof b, [() => [{ }, withPrototype({ })], () => [{ }, withPrototype([])]], "Function Final|Array");
    check("iterator_next", (a, b) => { for (b of a) break; }, [() => [[1]]], "None None BoolInt32 [CopyOnWriteArrayWithInt32, Original, Resizable] modes 2");
    check("iterator_next", (a, b) => { for (b of a) break; }, [() => [iterable(1, false)], () => [iterable(null, null)]], "Final Bool|Other BoolInt32|Other [Original, Resizable] modes 1");
    check("iterator_open", (a, b) => { for (b of a) break; }, [() => [iterable(1, false)], () => [withProxyAsNext(iterable(1, false))]], "Final Function|ProxyObject [NonArray, Resizable] modes 1");
    check("enumerator_get_by_val", (a, b) => { for (const key in a) b = a[key]; }, [() => [{ x: 1 }], () => [{ x: null }]], "BoolInt32|Other [Original, Resizable] modes 4");
    check("enumerator_put_by_val", a => { for (const key in a) a[key] = 1; }, [() => [{ x: 1 }]], "[Original, Resizable] modes 4");
}

if (globalThis.Thread)
    new Thread(test).join();
else
    test();
