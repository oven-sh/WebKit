// A substring rope keeps its base alive, and the base keeps its characters alive. A substring of fewer than 13 code units is
// a rope only of a base that holds at most 128 code units, its own or those of the string whose buffer it shares:
// JSRopeString::shouldMakeSubstringRope(). Every other short substring is a copy, in each tier.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

// A string with the same characters, in a buffer of its own that nothing else refers to, in every tier.
function flat(string) {
    const copy = JSON.parse(JSON.stringify(string));
    shouldBe(isRope(copy), false, "isRope of a parsed string");
    return copy;
}

// Symbol() asks for the characters of its description, in every tier: a substring rope that it is given has them in the
// buffer of its base from then on.
function resolve(rope) {
    Symbol(rope);
    shouldBe(isRope(rope), false, "isRope of a resolved rope");
}

const widths = [
    { name: "8-bit", firstCodeUnit: 0x61, filler: "x", pairIsInCache: true, pieceIs8Bit: true, bytesPerCodeUnit: 1 },
    { name: "16-bit", firstCodeUnit: 0x430, filler: "\u0416", pairIsInCache: false, pieceIs8Bit: false, bytesPerCodeUnit: 2 },
    { name: "Latin-1 in 16-bit", firstCodeUnit: 0x61, filler: "\u0416", pairIsInCache: true, pieceIs8Bit: true, bytesPerCodeUnit: 2 },
];

const minLengthOfSubstringOfLongBase = 13;
const maxBaseLengthForShortSubstring = 128;
const offsetOfPiece = 4;

function pieceOf(width, length) {
    let piece = "";
    for (let i = 0; i < length; ++i)
        piece += String.fromCharCode(width.firstCodeUnit + i);
    return piece;
}

// `length` code units: a filler, and the piece between two commas.
function baseOf(width, length, piece) {
    const head = width.filler.repeat(offsetOfPiece - 1) + "," + piece + ",";
    const base = flat(head + width.filler.repeat(length - head.length));
    shouldBe(base.length, length, "length of a base");
    return base;
}

// The characters of `base`, in the buffer of a string with `margin` more code units on each side: a substring rope that is
// resolved shares the buffer of its base.
function baseInBufferOfAnother(width, base, margin) {
    const filler = width.filler.repeat(margin);
    const part = flat(filler + base + filler).substring(margin, margin + base.length);
    shouldBe(isRope(part), true, "isRope of a long substring");
    resolve(part);
    shouldBe(part, base, "a resolved substring");
    return part;
}

const makersByPosition = {
    slice: (base, start, length) => base.slice(start, start + length),
    substring: (base, start, length) => base.substring(start, start + length),
    substr: (base, start, length) => base.substr(start, length),
};

const makersBySearch = {
    "split": base => base.split(",")[1],
    "split with a RegExp": base => base.split(/,/)[1],
    "exec, group": base => /,([^,]+),/.exec(base)[1],
    "exec, named group": base => /,(?<piece>[^,]+),/.exec(base).groups.piece,
    "exec, whole match": base => /(?<=,)[^,]+(?=,)/.exec(base)[0],
    "match": base => base.match(/,([^,]+),/)[1],
    "match, global": base => base.match(/(?<=,)[^,]+(?=,)/g)[0],
    "matchAll": base => [...base.matchAll(/,([^,]+),/g)][0][1],
    "replace with a function": base => {
        let piece;
        base.replace(/,([^,]+),/, (match, group) => {
            piece = group;
            return match;
        });
        return piece;
    },
    "RegExp.$1": base => {
        /,([^,]+),/.exec(base);
        return RegExp.$1;
    },
};

function isRopeExpected(width, lengthOfBufferOwner, length) {
    if (length === 1 || (length === 2 && width.pairIsInCache))
        return false;
    return length >= minLengthOfSubstringOfLongBase || lengthOfBufferOwner <= maxBaseLengthForShortSubstring;
}

function check(maker, name, { width, base, piece, lengthOfBufferOwner }) {
    const made = maker(base, offsetOfPiece, piece.length);
    const message = `${name} of ${piece.length} of ${base.length} ${width.name} code units in a buffer of ${lengthOfBufferOwner}`;
    // Before the comparison, which may look at the characters.
    const isRopeOfMade = isRope(made);
    shouldBe(isRopeOfMade, isRopeExpected(width, lengthOfBufferOwner, piece.length), `isRope of ${message}`);
    // A copy of Latin-1 characters of a 16-bit base is 8-bit, as those characters are once a rope of them is resolved.
    if (!isRopeOfMade)
        shouldBe(is8BitString(made), width.pieceIs8Bit, `is8BitString of ${message}`);
    shouldBe(made, piece, message);
}

const lengthsOfPieces = [1, 2, 3, 6, 7, 12, 13, 20];
const lengthsOfBases = [64, 124, 128, 129, 8192];
const cases = [];
for (const width of widths) {
    for (const lengthOfPiece of lengthsOfPieces) {
        const piece = pieceOf(width, lengthOfPiece);
        for (const lengthOfBase of lengthsOfBases) {
            const base = baseOf(width, lengthOfBase, piece);
            cases.push({ width, base, piece, lengthOfBufferOwner: lengthOfBase });
            if (lengthOfBase > maxBaseLengthForShortSubstring)
                continue;
            // With a margin of 2, the buffers of the bases of 124 and of 128 code units have 128 and 132.
            for (const margin of [2, 4096])
                cases.push({ width, base: baseInBufferOfAnother(width, base, margin), piece, lengthOfBufferOwner: lengthOfBase + 2 * margin });
        }
    }
}

for (const testCase of cases) {
    for (const [name, maker] of Object.entries(makersByPosition))
        check(maker, name, testCase);
    for (const [name, maker] of Object.entries(makersBySearch))
        check(maker, name, testCase);
}

// The compilers make substring ropes of flat strings themselves.
for (let i = 0; i < testLoopCount; ++i) {
    for (const [name, maker] of Object.entries(makersByPosition))
        check(maker, name, cases[i % cases.length]);
}

// A short substring of a substring is a substring of the base of that one.
for (let i = 0; i < testLoopCount; ++i) {
    const { width, base, piece, lengthOfBufferOwner } = cases[i % cases.length];
    if (piece.length < 3)
        continue;
    const outer = base.substring(1, offsetOfPiece + piece.length + 20);
    shouldBe(isRope(outer), true, "isRope of a long substring");
    const inner = outer.substring(offsetOfPiece - 1, offsetOfPiece - 1 + piece.length);
    shouldBe(isRope(inner), isRopeExpected(width, lengthOfBufferOwner, piece.length), `isRope of ${piece.length} of a substring of ${base.length} ${width.name} code units in a buffer of ${lengthOfBufferOwner}`);
    shouldBe(inner, piece, "substring of a substring");
}

// What the rule is for: a kept piece of fewer than 13 code units keeps no long text alive, whoever made it. trim() and a
// replacement by nothing are here and not above: they make a rope in some tiers and share the buffer of the text in others.
const lengthOfText = 8192;
const numberOfTexts = 100;
const sliceOfText = (text, length) => text.slice(2, 2 + length);
const makersOfKeptPieces = {
    "slice": sliceOfText,
    "slice, compiled": sliceOfText,
    "exec, group": text => /,([^, ]+) *,/.exec(text)[1],
    "split": text => text.split(/ *,/, 2)[1],
    "trim": text => text.slice(2, lengthOfText - 1).trim(),
    "trimEnd": text => text.slice(2, lengthOfText - 1).trimEnd(),
    "replacement of the spaces at the end by nothing": text => text.slice(2, lengthOfText - 1).replace(/\s+$/, ""),
};

// A first code unit of the width, ",", the piece, spaces in place of a filler, and ",". No two texts have the same piece.
function textOf(width, lengthOfPiece, index) {
    let number = String(index);
    if (!width.pieceIs8Bit)
        number = number.replace(/\d/g, digit => String.fromCharCode(0x660 + Number(digit)));
    const piece = pieceOf(width, lengthOfPiece - number.length) + number;
    const head = width.filler + "," + piece;
    const text = flat(head + " ".repeat(lengthOfText - head.length - 1) + ",");
    shouldBe(text.length, lengthOfText, "length of a text");
    return { text, piece };
}

// The pieces are the elements of an array that stays, and of nothing else: a register of a frame may still hold the last ones.
const keptPieces = [];
function keepPieces(width, make, lengthOfPiece) {
    for (let i = 0; i < numberOfTexts; ++i) {
        const { text, piece } = textOf(width, lengthOfPiece, i);
        const made = make(text, lengthOfPiece);
        keptPieces.push(made);
        shouldBe(made.length, lengthOfPiece, "length of a kept piece");
        if (i === numberOfTexts - 1)
            shouldBe(made, piece, "the last kept piece");
    }
}
noInline(keepPieces);

// Of the bytes of the texts, the part that is alive for the pieces alone.
function partOfTextsKeptAlive(width, make, lengthOfPiece) {
    keepPieces(width, make, lengthOfPiece);
    fullGC();
    const withPieces = memoryUsageStatistics().extraMemorySize;
    keptPieces.length = 0;
    fullGC();
    return (withPieces - memoryUsageStatistics().extraMemorySize) / (numberOfTexts * lengthOfText * width.bytesPerCodeUnit);
}

for (const width of widths) {
    for (const [name, make] of Object.entries(makersOfKeptPieces)) {
        if (name.endsWith(", compiled")) {
            const { text } = textOf(width, 7, 0);
            for (let i = 0; i < testLoopCount; ++i)
                make(text, 3 + i % 12);
        }
        for (const lengthOfPiece of [3, 7, 12]) {
            const part = partOfTextsKeptAlive(width, make, lengthOfPiece);
            if (!(part < 0.05))
                throw new Error(`${name} of ${lengthOfPiece} of ${width.name} code units keeps ${part} of the texts alive`);
        }
    }
    // That the number is one of kept texts: a slice of 13 code units is a rope.
    const part = partOfTextsKeptAlive(width, sliceOfText, 13);
    if (!(part > 0.9))
        throw new Error(`slice of 13 of ${width.name} code units keeps ${part} of the texts alive`);
}
