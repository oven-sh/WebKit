//@ runDefault

// The functions of a class share one table of the private names of the class. With a table for each function, the
// class below took 155 MB where it is defined, 155 MB more where each method is first called and creates a function,
// and 620 MB where it is decoded from a bytecode cache.

const megabyte = 1024 * 1024;
const names = 2060;
const functions = 2000;

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(message + ": expected " + expected + " but got " + actual);
}

// What `run` leaves behind in the footprint of the process, which may be no more than `limit`.
function shouldKeepLessThan(limit, what, run) {
    fullGC();
    const before = MemoryFootprint().current;
    const result = run();
    fullGC();
    const kept = MemoryFootprint().current - before;
    if (kept > limit)
        throw new Error(what + " keeps " + (kept / megabyte).toFixed(0) + " MB, which is more than " + (limit / megabyte).toFixed(0) + " MB");
    return result;
}

let source = "(class Many {\n";
for (let i = 0; i < names; i++)
    source += `#p${i} = ${i};\n`;
for (let i = 0; i < functions; i++)
    source += `m${i}() { return () => this.#p${i}; }\n`;
source += "static callAll(object) { let sum = 0;\n";
for (let i = 0; i < functions; i++)
    source += `sum += object.m${i}()();\n`;
source += "return sum; }\n})";
const sum = functions * (functions - 1) / 2;

const Many = shouldKeepLessThan(40 * megabyte, "a class with " + names + " private names and " + functions + " methods", () => (0, eval)(source));

const result = shouldKeepLessThan(40 * megabyte, "the first call of each method", () => Many.callAll(new Many));
shouldBe(result, sum, "the sum of what the functions read");

// The program is evaluated in two realms. A function is decoded where it is first called.
const results = shouldKeepLessThan(150 * megabyte, "the class from a bytecode cache", () => evalTwiceFromTransientBytecodeCache("(() => { const Many = " + source + "; return Many.callAll(new Many); })()"));
shouldBe(results[0], sum, "the sum from decoded code");
shouldBe(results[1], sum, "the sum from decoded code that is evaluated again");
