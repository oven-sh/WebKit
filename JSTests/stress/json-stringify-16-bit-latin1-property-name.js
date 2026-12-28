function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value: ${actual}, expected ${expected}`);
}

// A name that the source spells is already an 8-bit atom, so each one is made at run time.
let count = 0;
function wide(text) {
    return $vm.make16BitStringIfPossible(`k${String(count++).padStart(5, "0")}${text}`);
}

for (const text of ["", "name", "\u00e9\u00ff", "\"\\\n\u0000", "\u2014", "\ud800", "x".repeat(249), "x".repeat(250), "x".repeat(251)]) {
    for (const value of [1, "text", "\u2014", undefined, "y".repeat(10000)]) {
        const object = { [wide(text)]: { [wide("inner")]: value, plain: 1 }, [wide(text)]: value, last: [{ [wide(text)]: null }] };
        for (const gap of [undefined, 2]) {
            // A replacer takes the generic path.
            const expected = JSON.stringify([object, object, object], (_, value) => value, gap);
            for (let i = 0; i < 5; i++)
                shouldBe(JSON.stringify([object, object, object], null, gap), expected);
        }
    }
}
