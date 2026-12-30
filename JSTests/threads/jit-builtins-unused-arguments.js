//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// An exit in front of an intrinsic has the arguments that the intrinsic makes no use of.
const map = new Map([[1, 2]]), set = new Set([1]), lock = new Lock, words = new Int32Array(1), object = { x: 0 }, weakMap = new WeakMap, nothing = () => { };
function* generator() { yield; }
const calls = [
    ["map.keys()", "next"], ["map.entries()", "next"], ["set.values()", "next"], ["[1].values()", "next"], ["'a'[Symbol.iterator]()", "next"],
    ["'a'.matchAll(/a/g)", "next"], ["generator()", "next", "0"], ["map", "keys"], ["set", "values"], ["map", "get", "1"], ["map", "set", "1, 2"],
    ["set", "has", "1"], ["set", "delete", "0"], ["weakMap", "set", "object, 1"], ["lock", "hold", "nothing"], ["/a/g", "test", "'a'"], ["/a/y", "exec", "'a'"],
    ["[1]", "pop"], ["[1]", "shift"], ["[1]", "indexOf", "1, 0"], ["[2, 1]", "sort", "(a, b) => a - b"], ["new Date(0)", "getTime"], ["Math", "random"],
    ["Atomics", "load", "words, 0"], ["Atomics", "add", "object, 'x', 0"],
];
const failures = [];
for (const [receiver, name, ...rest] of calls) {
    const make = eval(`() => ${receiver}`);
    const call = eval(`(receiver, name, choice) => (receiver[name](${[...rest, "choice ? 1 : 2"]}), currentTier()) // ${receiver} ${name}`);
    noInline(call);
    let i = 0, last;
    shouldReachTier(`${receiver}.${name}()`, () => call(make(), [...name].join(""), ++i & 1));
    call({ other(...all) { last = all.at(-1); } }, "other", 1);
    if (last !== 1)
        failures.push(`${receiver}.${name}()`);
}
shouldBe(failures.join(), "");
