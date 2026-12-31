//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/hot-races.js", "caller relative");

const arrays = lines`
    [10, 11, 12, 13, 14, 15]
    Array.of(10, 11, 12, 13, 14, 15)
    Array.of(10, 11, 12, 13, 14, 15.5)
    Array.of(10, 11, 12, 13, 14, "last")
    Array.from({ length: 300 }, (_, i) => i + 10)
    Array.from({ length: 300 }, (_, i) => i < 299 ? i + 10 : 0.5)
    (array => (ensureArrayStorage(array), array))(Array.of(10, 11, 12, 13, 14, 15))`;

raceHotCode({
    reads: {
        subjects: arrays,
        reads: lines`
            x[3]
            x[3] | 0
            x[5]
            x[6]
            x.length
            3 in x
            x.at(3)
            x.indexOf(13)
            x.includes(13)
            x.slice(2, 4)[1]
            [...x][3]
            x.concat(x)[3]
            ((a, b, c, d) => d).apply(null, x)`,
        changes: lines`
            x[3] = 1; x[3] = 2
            x[0] = 0.5; x[3] = 1.5; x[0] = { }; x[3] = "two"
            x[3] = "one"
            x[3] = 5e-324
            x.pop(); x.push(1)
            x.push(...Array(1000).fill(9)); x[3] = 1
            x.length = 2; x.push(1, 2)
            x.length = 0; fullGC()
            x.pop(); x.pop(); x.pop()
            x.shift(); x.shift(); x.shift()
            x.unshift(1); x.unshift(2); x.splice(1, 4)
            x.reverse(); x.fill(1, 3, 4)
            delete x[3]
            ensureArrayStorage(x); x.shift(); Object.freeze(x)
            Object.defineProperty(x, 3, { get: () => 1 })`,
    },
    // Every element is 7 whenever it is there, and the 8 is always there.
    churn: {
        subjects: ["8", "8.5", "new Number(8)"].map(last => `[...Array(200).fill(7), 8, ${last}]`),
        reads: lines`
            x.includes(8)
            x.indexOf(8) >= 0
            x.slice().every(element => element >= 7 && element < 9)
            (length => (new Array(100).fill(1), x[length - 1] ?? 7) >= 7)(x.length)`,
        changes: lines`
            for (const i of Array(400).keys()) i < 200 ? x.shift() : x.unshift(7)
            for (const i of Array(40).keys()) i & 1 ? x.splice(0, 0, ...Array(200).fill(7)) : x.splice(0, 200)
            for (const i of Array(2000).keys()) x[i % 200] = new Number(7), x.push(7), i % 500 || edenGC(); x.length = 201`,
    },
    aliases: {
        subjects: arrays.map(array => `(array => array.alias = array)(${array})`),
        reads: ["x[3] + (x.alias[3] = n) >= 0 && x[3] - n"],
        changes: ["x[0] = 0.5; x[0] = { }; ensureArrayStorage(x)", "x.push(...Array(1000).fill(9))"],
    },
    stores: {
        subjects: arrays,
        reads: lines`
            x[3]++ - n
            x[2 + (n & 1)]++ - (n >> 1) - (n & 1)`,
        changes: lines`
            x[0] = 0.5; x[0] = { }; ensureArrayStorage(x)
            for (const i of Array(5000).keys()) x.push(9)
            for (const i of Array(200).keys()) x["p" + i] = 9
            for (const i of Array(30).keys()) x.length = i & 1 ? 4 : 1000
            x[1e6] = 9; Object.seal(x)`,
    },
    appends: {
        subjects: arrays,
        reads: lines`
            x.push(n) - n
            x[x.length] = n, x.length - n
            x.push(n), x.length -= 1, x.length
            x.push(n, n), x.pop() + x.pop() - 2 * n
            n & 1 ? x.pop() - n : x.push(n + 1) * 0`,
        changes: lines`
            x[0] = 0.5; x[0] = { }; ensureArrayStorage(x)
            for (const i of Array(200).keys()) x["p" + i] = 9
            for (const i of Array(5000).keys()) if (x[0]++ !== i + 10) throw new Error("a write was lost")`,
    },
    // A raw double that is stored after the array has been converted would be taken for a pointer.
    storesToChangedElement: {
        subjects: arrays,
        reads: lines`
            x[3] = 13, x.verdict
            x[3] = 2.2e-314, x.verdict`,
        changes: lines`
            x[0] = 0.5; x[0] = { }; x.verdict = typeof x[3]
            Object.defineProperty(x, 3, { value: 1, writable: false }); sleepSeconds(1e-4); x.verdict = x[3]
            x.length = 0; x.push(1); x.verdict = x.every(element => typeof element === "number")`,
    },
    badTime: {
        script: "",
        subjects: lines`
            [10, , 12]
            [10.5, , 12]
            ["ten", , 12]
            { 0: 10, 2: 12, length: 3, __proto__: Array.prototype }`,
        reads: lines`
            x[0]
            x[1]
            x[5]
            1 in x
            [...x][1]
            [x[0]][1]
            new Array(3)[1]
            ((...rest) => rest[1])(0)
            (function () { return arguments[1]; })(0)
            (array => (array[1] = 1, Object.hasOwn(array, 1)))([x[0]])
            (array => (array.push(1), Object.hasOwn(array, 1)))([x[0]])`,
        changes: lines`
            Array.prototype[1] = 2; Object.prototype[5] = 2
            Object.defineProperty(Object.prototype, 1, { get: () => 2, set() { } }); x[0] = 2
            Object.setPrototypeOf(Array.prototype, new Proxy({ 1: 2, 5: 2 }, { }))
            $vm.haveABadTime(globalThis); x[0] = 2`,
    },
    arguments: {
        subjects: lines`
            (function (a) { return arguments; })(10, 11)
            (function (a) { (() => a); return arguments; })(10, 11)
            (function (a) { "use strict"; return arguments; })(10, 11)`,
        reads: lines`
            x[0]
            x.length
            Math.abs.apply(null, x) | 0`,
        changes: lines`
            x[0] = 1; x[0] = "2"
            delete x[0]; x.length = 0
            Object.defineProperty(x, 0, { get: () => 1 })`,
    },
});
