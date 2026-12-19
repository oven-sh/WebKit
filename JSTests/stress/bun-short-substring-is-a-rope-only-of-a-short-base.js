// A substring rope keeps its base alive, and the base keeps its characters alive. A substring of fewer than 13 code units is
// a rope only of a base of at most 128 code units in a buffer of its own: JSRopeString::shouldMakeSubstringRope(). Every
// other short substring is a copy. Each maker of substrings follows the rule, in each tier.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

function flat(string) {
    const copy = string.split("").join("");
    shouldBe(isRope(copy), false, "isRope of a joined string");
    return copy;
}

const widths = [
    { name: "8-bit", firstCodeUnit: 0x61, filler: "x", pairIsInCache: true },
    { name: "16-bit", firstCodeUnit: 0x430, filler: "\u0416", pairIsInCache: false },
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

// The characters of `base`, in the buffer of a longer string: a substring rope that is resolved shares the buffer of its base.
// Symbol() asks for the characters of its description, in every tier.
function baseInBufferOfAnother(base) {
    const spaces = " ".repeat(4096);
    const part = flat(spaces + base + spaces).substring(spaces.length, spaces.length + base.length);
    shouldBe(isRope(part), true, "isRope of a long substring");
    Symbol(part);
    shouldBe(isRope(part), false, "isRope of a resolved substring");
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

function isRopeExpected(width, baseLength, length, baseHasItsOwnBuffer) {
    if (length === 1 || (length === 2 && width.pairIsInCache))
        return false;
    return length >= minLengthOfSubstringOfLongBase || (baseLength <= maxBaseLengthForShortSubstring && baseHasItsOwnBuffer);
}

function check(maker, name, width, base, piece, baseHasItsOwnBuffer) {
    const made = maker(base, offsetOfPiece, piece.length);
    const message = `${name} of ${piece.length} of ${base.length} ${width.name} code units${baseHasItsOwnBuffer ? "" : " in the buffer of another string"}`;
    // Before the comparison, which may look at the characters.
    shouldBe(isRope(made), isRopeExpected(width, base.length, piece.length, baseHasItsOwnBuffer), `isRope of ${message}`);
    shouldBe(made, piece, message);
}

const lengthsOfPieces = [1, 2, 3, 6, 7, 12, 13, 20];
const lengthsOfBases = [64, 128, 129, 8192];
const cases = [];
for (const width of widths) {
    for (const lengthOfPiece of lengthsOfPieces) {
        const piece = pieceOf(width, lengthOfPiece);
        for (const lengthOfBase of lengthsOfBases) {
            const base = baseOf(width, lengthOfBase, piece);
            cases.push({ width, base, piece, baseHasItsOwnBuffer: true });
            if (lengthOfBase <= maxBaseLengthForShortSubstring)
                cases.push({ width, base: baseInBufferOfAnother(base), piece, baseHasItsOwnBuffer: false });
        }
    }
}

for (const { width, base, piece, baseHasItsOwnBuffer } of cases) {
    for (const [name, maker] of Object.entries(makersByPosition))
        check(maker, name, width, base, piece, baseHasItsOwnBuffer);
    for (const [name, maker] of Object.entries(makersBySearch))
        check(maker, name, width, base, piece, baseHasItsOwnBuffer);
}

// The compilers make substring ropes of flat strings themselves.
for (let i = 0; i < testLoopCount; ++i) {
    const { width, base, piece, baseHasItsOwnBuffer } = cases[i % cases.length];
    for (const [name, maker] of Object.entries(makersByPosition))
        check(maker, name, width, base, piece, baseHasItsOwnBuffer);
}

// A short substring of a substring is a substring of the base of that one.
for (let i = 0; i < testLoopCount; ++i) {
    const { width, base, piece, baseHasItsOwnBuffer } = cases[i % cases.length];
    if (piece.length < 3)
        continue;
    const outer = base.substring(1, offsetOfPiece + piece.length + 20);
    shouldBe(isRope(outer), true, "isRope of a long substring");
    const inner = outer.substring(offsetOfPiece - 1, offsetOfPiece - 1 + piece.length);
    shouldBe(isRope(inner), isRopeExpected(width, base.length, piece.length, baseHasItsOwnBuffer), `isRope of ${piece.length} of a substring of ${base.length} ${width.name} code units`);
    shouldBe(inner, piece, "substring of a substring");
}
