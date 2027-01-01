//@ skip if $useCompressedHeap
//@ runDefault
//@ runFTLNoCJIT
//@ runFTLEager

// The atom table and the symbol registry are the process's. Every agent makes, finds and drops the same names at once.
function workload() {
    function shouldBe(actual, expected) {
        if (actual !== expected)
            throw new Error("bad value: " + String(actual) + ", expected: " + String(expected));
    }

    function get(object, prefix, suffix) { return object[prefix + suffix]; }
    noInline(get);
    function getMissing(object, prefix, suffix) { return object[prefix + suffix]; }
    noInline(getMissing);
    function put(object, key, value) { object[key] = value; }
    noInline(put);

    const makers = [
        (prefix, suffix) => prefix + suffix,
        (prefix, suffix) => [prefix, suffix].join(""),
        (prefix, suffix) => ["<", prefix, suffix, ">"].join("").slice(1, -1),
        // 16-bit, also where every character is Latin-1.
        (prefix, suffix) => ["\u3042", prefix, suffix].join("").slice(1),
        (prefix, suffix) => ["\u3042", prefix].join("").slice(1) + suffix,
        (prefix, suffix) => JSON.parse('["' + prefix + suffix + '"]')[0],
    ];
    const prefixes = ["key", "\u043a\u043b\u044e\u0447", "k".repeat(40), "k".repeat(100), "k".repeat(2000)];

    for (let round = 0; round < 40; ++round) {
        const object = {};
        const symbols = [];
        for (let i = 0; i < 100; ++i) {
            const prefix = prefixes[i % prefixes.length];
            const suffix = "-" + (i + 10 * round);
            const key = makers[(round + i) % makers.length](prefix, suffix);
            put(object, key, i);
            symbols.push(Symbol.for(key));
            put(object, symbols[i], key);
        }

        const copy = JSON.parse(JSON.stringify(object));
        const entries = Object.entries(copy);
        shouldBe(entries.length, symbols.length);
        for (let i = 0; i < entries.length; ++i) {
            const prefix = prefixes[i % prefixes.length];
            const suffix = "-" + (i + 10 * round);
            shouldBe(entries[i][0], prefix + suffix);
            shouldBe(get(object, prefix, suffix), i);
            shouldBe(get(copy, prefix, suffix), i);
            // A name of a later round: another agent may have it already.
            shouldBe(getMissing(object, prefix, "-" + (i + 10 * round + 100)), undefined);
            shouldBe(Symbol.for(prefix + suffix), symbols[i]);
            shouldBe(object[symbols[i]], Symbol.keyFor(symbols[i]));
        }

        if (!(round % 8))
            gc();
    }
}

const numberOfAgents = 4;
for (let i = 0; i < numberOfAgents; ++i) {
    $262.agent.start(`${workload}
        $262.agent.receiveBroadcast(() => {
            let result = "ok";
            try {
                workload();
            } catch (error) {
                result = String(error);
            }
            $262.agent.report(result);
            $262.agent.leaving();
        });`);
}
$262.agent.broadcast(new SharedArrayBuffer(4));

for (let i = 0; i < numberOfAgents; ++i) {
    const report = waitForReport();
    if (report !== "ok")
        throw new Error(report);
}
