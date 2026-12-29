//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// One thread makes ropes and substrings, and all use the newest, which the others resolve and turn into atoms meanwhile.
function raceOnStrings(make, use) {
    const box = { string: make() };
    const names = { };
    noInline(make);
    const step = new Function("box", "use", `return () => { use(box.string); return currentTier() >= requiredTier; } // ${use.toString().length}`)(box, use);
    raceOptimized(30000, step, step, i => {
        const string = box.string = make();
        for (let delay = i & 31; delay--;)
            box.string;
        names[string];
        return currentTier() >= requiredTier;
    });
}

const parts = ["a long enough ", "piece of text", "\u0100 piece", "--a long enough piece of text--", "\u0100a long enough piece of text"];
const text = "a long enough piece of text";
const table = { [text]: 1, [text + "!"]: 2 };
const map = new Map([[text, 1]]);

// The last is 16-bit, and its atom is not.
for (const make of [() => parts[0] + parts[1], () => parts[3].slice(2, -2), () => parts[4].slice(1)]) {
    raceOnStrings(make, string => {
        shouldBe(string.length, text.length);
        assert(string === "a long enough piece of text");
        switch (string) {
        case "other": case "a long enough piece of tex!":
            assert(false);
        case "a long enough piece of text":
            return;
        }
        assert(false);
    });
    raceOnStrings(make, string => {
        shouldBe(table[string + "!"], 2);
        assert(table.hasOwnProperty(string));
        shouldBe(map.get(string), 1);
    });
    raceOnStrings(make, string => {
        assert(string.startsWith("a lo") && string.endsWith("text") && string < "b");
        shouldBe(string.slice(2, 6), "long");
        shouldBe(string.charCodeAt(2), 108);
        shouldBe(string.indexOf("p"), 14);
        assert(/^a l.*t$/.test(string));
    });
}

// A rope gets the width of parts that are being resolved.
raceOnStrings(() => parts[0] + parts[2], string => {
    for (let i = 0; i < 4; ++i)
        shouldBe((string + parts[1]).charCodeAt(14), 0x100);
});
raceOnStrings(() => parts[0] + parts[1], string => {
    assert(is8BitString(string + parts[1]) && is8BitString(parts[1] + string));
});

const symbol = Symbol("shared");
runOptimized(i => {
    let count = 0;
    for (const character of text)
        count += character.length;
    shouldBe(count, text.length);
    shouldBe(Number(String(i)), i);
    shouldBe(parseInt(i.toString(16), 16), i);
    shouldBe(` ${text} `.trim().toUpperCase().toLowerCase().split(" ")[1], "long");
    shouldBe(symbol.toString(), "Symbol(shared)");
    shouldBe((BigInt(i) << 70n) / (1n << 70n) + 1n, BigInt(i + 1));
    return currentTier() >= requiredTier;
});
