// MakeAtomString is typed as an atom, and includes() and === then compare pointers. Its result has to be one also when
// it is a long flat string whose StringImpl another cell has just had atomized, without that StringImpl becoming the atom.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error("bad value: " + actual + ", expected " + expected);
}

function isIncluded(object, names, prefix, text) {
    const key = prefix + text;
    return names.includes(key) && Object.hasOwn(object, key);
}
noInline(isIncluded);

function test(text) {
    // The messages are cells of their own, with the StringImpl of the text.
    const cellOfText = () => new Error(text).message;
    const object = { [cellOfText()]: 1 };
    const names = Object.keys(object);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(isIncluded(object, names, "", cellOfText()), true);
}

// The atom is an 8-bit copy.
test($vm.make16BitStringIfPossible("w".repeat(100)));

// The text has an atom already.
const holder = { ["n".repeat(100)]: 1 };
test("n".repeat(100));
