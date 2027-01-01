function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(what + ": got " + actual + ", expected " + expected);
}

// No string here is used as a property name unless a test says so: that would make it an atom.
let nextID = 0;
function newValue(length, filler = "_") {
    return (nextID++).toString(36).padStart(length, filler);
}

// The parser looks values up by their source text only where enough text follows.
const padding = " ".repeat(64);
const quoted = value => '"' + value + '"';
const escaped = value => quoted("\\u" + value.charCodeAt(0).toString(16).padStart(4, "0") + value.slice(1));
const parsers = {
    array: values => JSON.parse("[" + values.map(quoted) + "]" + padding),
    unpadded: values => JSON.parse("[" + values.map(quoted) + "]"),
    objects: values => JSON.parse(JSON.stringify(values.map(v => ({ v }))) + padding).map(o => o.v),
    escapes: values => JSON.parse("[" + values.map(escaped) + "]" + padding),
    wide: values => JSON.parse("[" + values.map(quoted) + ',"\u3042"]' + padding).slice(0, -1),
    reviver: values => JSON.parse("[" + values.map(quoted) + "]" + padding, (key, value) => value),
    separate: values => values.map(value => JSON.parse(quoted(value))),
};

function parse(name, values) {
    let result = parsers[name](values);
    shouldBe(result.length, values.length, name);
    for (let i = 0; i < values.length; ++i)
        shouldBe(result[i], values[i], name);
    return result;
}

// Several batches of values that no cache holds, so that the parser decides anew whether it has the atom table to itself.
const manyValues = JSON.stringify(Array.from({ length: 1000 }, (_, i) => "<" + (1000 + i) + ">"));
const atomizesAtOnce = () => $vm.isAtomString(JSON.parse(quoted(newValue(16))));

const deadline = Date.now() + 240000;

// Waits for a moment at which both threads run. The decision stands for a batch, so it cannot change twice in a few values.
function parseAmongThreads(name, makeValues) {
    while (Date.now() < deadline) {
        JSON.parse(manyValues);
        if (atomizesAtOnce())
            continue;
        let result = parse(name, makeValues());
        if (!atomizesAtOnce())
            return result;
    }
    throw new Error(name + ": every value became an atom while another thread was parsing");
}

function shouldAtomizeAtOnce(what) {
    // More batches than the parser remembers another thread for.
    for (let i = 0; i < 10; ++i)
        JSON.parse(manyValues);
    for (let name in parsers)
        shouldBe($vm.isAtomString(parse(name, [newValue(16)])[0]), true, name + ", " + what);
}

// A collection between two occurrences makes the second one a first one.
function shouldAtomizeRepeat(name, makeValue) {
    for (let attempt = 0; attempt < 100; ++attempt) {
        let [first, other, second] = parseAmongThreads(name, () => {
            let value = makeValue();
            return [value, newValue(8), value];
        });
        shouldBe($vm.isAtomString(other), false, name + ", between repeats");
        if ($vm.isDefinitelyAtomString(first) && $vm.isDefinitelyAtomString(second))
            return;
    }
    throw new Error(name + ": a repeated value did not become an atom");
}

shouldAtomizeAtOnce("one thread");

const [idle, parsing, leaving] = [0, 1, 2];
const order = new Int32Array(new SharedArrayBuffer(4));
$.agent.start(`
    $.agent.receiveBroadcast(buffer => {
        const order = new Int32Array(buffer);
        const text = ${JSON.stringify(manyValues)}.replaceAll("<", "(");
        for (;;) {
            $.agent.report("idle");
            Atomics.wait(order, 0, ${idle});
            if (Atomics.load(order, 0) === ${leaving})
                break;
            while (Atomics.load(order, 0) === ${parsing})
                JSON.parse(text);
        }
        $.agent.leaving();
    });
`);
$.agent.broadcast(order.buffer);

function tellAgent(what) {
    Atomics.store(order, 0, what);
    Atomics.notify(order, 0);
}

function waitUntilAgentIsIdle() {
    while ($.agent.getReport() === null)
        $.agent.sleep(1);
}

waitUntilAgentIsIdle();
shouldAtomizeAtOnce("beside an idle thread");

tellAgent(parsing);

let names = { };
for (let name in parsers) {
    for (let filler of ["_", "\u00e9", "\u3042"]) {
        for (let length of [5, 16]) {
            shouldBe($vm.isAtomString(parseAmongThreads(name, () => [newValue(length, filler)])[0]), false, name + ", once");
            shouldAtomizeRepeat(name, () => newValue(length, filler));
        }
    }

    // The table has another atom for the text already.
    shouldAtomizeRepeat(name, () => {
        let value = newValue(12);
        names[value] = true;
        return value;
    });

    let values;
    let [asName, asKey] = parseAmongThreads(name, () => values = [newValue(12), newValue(12)]);
    names[values[0]] = 42;
    shouldBe(names[asName], 42, name + ", as a property name");
    shouldBe(new Map([[values[1], 42]]).get(asKey), 42, name + ", as the key of a Map");
    shouldBe(is8BitString(parseAmongThreads(name, () => [newValue(12)])[0]), true, name + ", width");

    for (let string of parseAmongThreads(name, () => ["", "a", "\u3044", "ab", newValue(17)].slice(name === "escapes" ? 1 : 0))) {
        if (string.length < 2)
            shouldBe($vm.isDefinitelyAtomString(string), true, name + ", at most one character");
    }
}

// More values than the cache holds, with collections that free the strings of its entries.
let pool = Array.from({ length: 6000 }, () => newValue(6));
for (let round = 0; round < 6; ++round) {
    let values = [];
    for (let i = 0; i < 8000; ++i)
        values.push(pool[(i % 4 ? i : i >> 1) % pool.length]);
    parse(round % 3 ? "array" : "wide", values);
    if (round % 2)
        fullGC();
    else
        edenGC();
}

Atomics.store(order, 0, idle);
waitUntilAgentIsIdle();
shouldAtomizeAtOnce("after the other thread has stopped");
tellAgent(leaving);
