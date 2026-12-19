//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// A thread that waits for long empties its caches and gives back pages of its heap and stack, wherever it is waiting.

function useCaches() {
    const results = [];
    for (let i = 0; i < 1500; i += 7) {
        const object = JSON.parse(`{ "a": ${i}, "name${i % 5}": "text${i % 3}", "b": [${i + 0.5}] }`);
        results.push(JSON.stringify(object), object.hasOwnProperty("name1"), object["name" + i % 5], "a,b".split(","), "a1b2".split(/\d/), "αβγ"[i % 3]);
    }
    return results.join();
}

const places = [
    wait => JSON.stringify(JSON.parse(`[{ "a": "x" }, { "a": "y" }, { "a": "x" }]`, (key, value) => (value === "y" && wait(), value))),
    wait => JSON.stringify([500, 5000, { toJSON: key => (wait(), key) }, 500, 0.5]),
    wait => [500, 5000, 0.5, { toString: () => (wait(), "x") }, 500].join(),
    wait => [0, 1].map(i => "a1b2c3".replace(/\d/g, digit => (i && digit === "2" && wait(), digit * 2))).join(),
    wait => (function recurse(depth) {
        const local = { text: "depth" + depth };
        return (depth ? recurse(depth - 1) : (wait(), "")) + local.text;
    })(200),
    wait => {
        const survivors = Array.from({ length: 3000 }, (_, i) => [i + 0.5, "text" + i]).filter((_, i) => !(i % 500));
        edenGC();
        const young = survivors.map(each => each.join());
        wait();
        return survivors.concat(young).join();
    },
];

const waits = [
    () => Atomics.wait({ value: 0 }, "value", 0, 800),
    () => Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 200),
];

const run = (place, wait) => useCaches() + place(wait) + useCaches();

const threads = places.map(place => waits.map(wait => new Thread(run, place, wait)));
const inEventLoop = new Thread(async () => useCaches() + await Atomics.waitAsync({ value: 0 }, "value", 0, 1200).value + useCaches());

places.forEach((place, i) => {
    const expected = run(place, () => { });
    for (const thread of threads[i])
        shouldBe(thread.join(), expected);
});
asyncTest(async () => shouldBe(await inEventLoop.join(), useCaches() + "timed-out" + useCaches()));
fullGC();
