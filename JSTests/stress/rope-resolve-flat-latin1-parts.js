function shouldHaveCharactersOf(string, parts) {
    let index = 0;
    for (let part of parts) {
        for (let i = 0; i < part.length; ++i) {
            if (string.charCodeAt(index++) !== part.charCodeAt(i))
                throw new Error(`bad value: ${string}, expected ${parts.join("")}`);
        }
    }
    if (string.length !== index)
        throw new Error(`bad length: ${string.length}, expected ${index}`);
}
noInline(shouldHaveCharactersOf);

function flat(length, first) {
    let codes = [];
    for (let i = 0; i < length; ++i)
        codes.push(first + i % 30);
    return String.fromCharCode(...codes);
}

function slice(length, first) {
    return flat(length + 5, first).slice(2, -3);
}

function nested(length, first) {
    return flat(length, first) + flat(20, first);
}

function wide(length, first) {
    return flat(length, 0x3000 + first);
}

function join(a, b, c) {
    return c === undefined ? a + b : `${a}${b}${c}`;
}
noInline(join);

function test(...parts) {
    shouldHaveCharactersOf(join(...parts), parts);

    // Property keys are resolved to atoms, through a buffer on the stack.
    let object = { [join(...parts)]: true };
    shouldHaveCharactersOf(Object.keys(object)[0], parts);
    if (!object[join(...parts)] || !(join(...parts) in object))
        throw new Error(`missing key: ${parts.join("")}`);
}
noDFG(test);

// Both sides of each length at which a part is copied differently.
for (let length of [1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 32, 33, 300]) {
    for (let make of [flat, slice, nested, wide]) {
        for (let otherLength of [1, 20]) {
            let other = flat(otherLength, 0xe0);
            test(make(length, 0x41), other);
            test(other, make(length, 0x41));
            test(make(length, 0x41), other, other);
            test(other, make(length, 0x41), other);
            test(other, other, make(length, 0x41));
        }
        test(make(length, 0x21), make(length, 0x41), make(length, 0x61));
    }
}

// A part of an 8-bit rope becomes 16-bit when it is atomized and the existing atom is 16-bit.
for (let usesSlice of [false, true]) {
    let object = { [$vm.make16BitStringIfPossible(flat(25, 0x41))]: 1 };
    let base = flat(25, 0x41);
    let part = usesSlice ? base.slice(2, -3) : base;
    let other = flat(20, 0xe0);
    let rope = other + part;
    if (!(base in object) || is8BitString(base) || !isRope(rope) || !is8BitString(rope))
        throw new Error("expected an 8-bit rope with a 16-bit part");
    shouldHaveCharactersOf(rope, [other, part]);
}
