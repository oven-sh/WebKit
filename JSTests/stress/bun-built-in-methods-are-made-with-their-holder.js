// Bun: the methods that upstream moved into the lazy static tables of six built-ins (WebKit/WebKit@fe29e6680e) are made with
// their holder here, as before. So a read of one of them does not change the order of the holder's own keys.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error("bad value: " + actual + " expected: " + expected);
}

const holders = { Array, Number, Object, Promise, RegExp, "String.prototype": String.prototype };
const keysOf = holder => Reflect.ownKeys(holder).map(String).join();
const before = { };
for (const name in holders)
    before[name] = keysOf(holders[name]);

// The places of the methods, behind the properties that the engine defines first. A member that is still a row of a table
// comes in front of all of them until something reads it: from, isFinite, resolve and their neighbours.
const placed = (holder, names) => Object.getOwnPropertyNames(holder).filter(name => names.includes(name)).join();
shouldBe(placed(Array, ["length", "name", "prototype", "of", "isArray", "fromAsync"]), "length,name,prototype,of,isArray,fromAsync");
shouldBe(placed(Number, ["prototype", "parseInt", "parseFloat", "isInteger"]), "prototype,parseInt,parseFloat,isInteger");
shouldBe(placed(Object, ["length", "name", "prototype", "hasOwn", "groupBy"]), "length,name,prototype,hasOwn,groupBy");
shouldBe(placed(Promise, ["prototype", "try"]), "prototype,try");
shouldBe(placed(RegExp, ["length", "name", "prototype", "escape"]), "length,name,prototype,escape");
shouldBe(placed(String.prototype, ["toString", "valueOf", "charAt", "at", "substring", "toLowerCase", "normalize", "trimStart", "isWellFormed", "toWellFormed", "constructor"]),
    "toString,valueOf,charAt,at,substring,toLowerCase,normalize,trimStart,isWellFormed,toWellFormed,constructor");

// Each read below would add its method at the end of the keys if the method were made at its first read.
const read = [
    Array.fromAsync, Array.isArray, Array.of, Number.isInteger, Object.groupBy, Object.hasOwn, Promise.try, RegExp.escape,
    "".toWellFormed, "".isWellFormed, "".normalize, "".split, "".matchAll, "".search, "".match, "".includes, "".endsWith, "".startsWith,
    "".trim, "".toLocaleUpperCase, "".toLocaleLowerCase, "".localeCompare, "".toUpperCase, "".toLowerCase, "".at, "".substr, "".slice,
    "".padEnd, "".padStart, "".repeat, "".replaceAll, "".replace, "".lastIndexOf, "".indexOf, "".concat, "".codePointAt, "".charCodeAt,
    "".charAt, "".valueOf, "".toString,
];
for (const method of read)
    shouldBe(typeof method, "function");
shouldBe(Array.isArray([]), true);
shouldBe(" a ".trim(), "a");
for (const name in holders)
    shouldBe(keysOf(holders[name]), before[name]);

// The same in a second realm.
const other = createGlobalObject();
const otherBefore = Reflect.ownKeys(other.String.prototype).map(String).join();
shouldBe(otherBefore, before["String.prototype"]);
shouldBe(other.String.prototype.trim.call(" b "), "b");
shouldBe(Reflect.ownKeys(other.String.prototype).map(String).join(), otherBefore);
