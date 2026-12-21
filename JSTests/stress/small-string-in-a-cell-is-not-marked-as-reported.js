function shouldBe(actual, expected, what)
{
    if (actual !== expected)
        throw new Error(`bad value for ${what}: expected:(${expected}),actual:(${actual})`);
}

// $vm.stringCost(string) is StringImpl::cost(): the bytes of the characters, or 0 once they are marked as reported.
// The heap counts the characters of a string from 257 bytes on. A string below that has nothing to report, and
// the cell that holds it must not mark it: the mark is a write to the string, and an atomic one if the string has
// another holder, like the cache of number strings.
function isUnmarked(string, bytes, what)
{
    shouldBe($vm.stringCost(string), bytes, what);
    shouldBe($vm.stringCost(string), 0, what + ", asked again");
}

function isMarked(string, what)
{
    shouldBe($vm.stringCost(string), 0, what);
}

function concat(n) { return "" + n; }
noInline(concat);
function viaString(n) { return String(n); }
noInline(viaString);
function viaToString(n) { return n.toString(); }
noInline(viaToString);
function viaJoin(n) { return [n].join(); }
noInline(viaJoin);

// Strings that the cache of number strings also holds. Each number is new, so each string is.
for (let i = 0; i < 20000; ++i) {
    let int32 = 1000000 + 3 * i;
    isUnmarked(concat(int32), 7, "int32");
    isUnmarked(viaString(int32 + 1), 7, "int32 by String()");
    isUnmarked(viaToString(int32 + 2), 7, "int32 by toString()");
    isUnmarked(concat(i + 1000000.5), 9, "double");
    isUnmarked(concat(2 ** 40 + i), 13, "int52");
    isUnmarked(BigInt(2 ** 40 + i).toString(), 13, "BigInt");
}

// The String side of the cache first, then the cell for the same string.
for (let i = 0; i < 5000; ++i) {
    let n = 5000000 + i;
    shouldBe(viaJoin(n), String.fromCharCode(53, 48, 48) + String(i).padStart(4, "0"), "join");
    isUnmarked(concat(n), 7, "int32 after join");
}

// A collection drops the cell, and the next conversion makes a cell for the string that the cache kept.
{
    let numbers = [];
    for (let i = 0; i < 100; ++i)
        numbers.push(7000000 + i);
    for (let n of numbers)
        shouldBe(concat(n).length, 7, "length");
    fullGC();
    for (let n of numbers)
        isUnmarked(concat(n), 7, "int32 after a collection");
}

// The limit, for a string that is made with its characters.
function letters(length, i) { return String.fromCharCode(97 + i % 26).repeat(length).toUpperCase(); }
function wideLetters(length, i) { return String.fromCharCode(0x3041 + i % 26).repeat(length); }
for (let i = 0; i < 2000; ++i) {
    isUnmarked(letters(256, i), 256, "256 bytes");
    isMarked(letters(257, i), "257 bytes");
    isUnmarked(wideLetters(128, i), 256, "128 UTF-16 code units");
    isMarked(wideLetters(129, i), "129 UTF-16 code units");
}

// And for a rope that becomes a string.
function resolved(start, last)
{
    let rope = start + last;
    shouldBe(rope.charCodeAt(rope.length - 1), last.charCodeAt(0), "last character");
    return rope;
}
noInline(resolved);
for (let i = 0; i < 2000; ++i) {
    isUnmarked(resolved(letters(255, i), "a"), 256, "rope of 256 bytes");
    isMarked(resolved(letters(256, i), "a"), "rope of 257 bytes");
    isUnmarked(resolved(wideLetters(127, i), "\u3042"), 256, "rope of 128 UTF-16 code units");
    isMarked(resolved(wideLetters(128, i), "\u3042"), "rope of 129 UTF-16 code units");
}
