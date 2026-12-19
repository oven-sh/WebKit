function shouldBe(actual, expected)
{
    if (actual !== expected)
        throw new Error(`bad value: expected:(${expected}),actual:(${actual})`);
}

// What the heap has been told of, in bytes: its own cells, and the characters of the strings that reported them.
function allocatedBy(make)
{
    let kept = [];
    let before = $vm.heapTotalBytesAllocated();
    for (let i = 0; i < count; ++i)
        kept.push(make(i));
    return $vm.heapTotalBytesAllocated() - before;
}
noInline(allocatedBy);

const count = 2000;

function letters(length, i) { return String.fromCharCode(97 + i % 26).repeat(length); }
function wideLetters(length, i) { return String.fromCharCode(0x3041 + i % 26).repeat(length); }

// The characters of a string count from 257 bytes on, when the string is made with them.
shouldBe(allocatedBy(i => letters(256, i)) < 256 * count, true);
shouldBe(allocatedBy(i => letters(257, i)) >= 257 * count, true);
shouldBe(allocatedBy(i => wideLetters(128, i)) < 256 * count, true);
shouldBe(allocatedBy(i => wideLetters(129, i)) >= 258 * count, true);

// And when a rope becomes a string with them.
function ropesOf(length, lettersOf, last)
{
    let starts = [];
    for (let i = 0; i < count; ++i)
        starts.push(lettersOf(length - 1, i));
    return i => {
        let rope = starts[i] + last;
        shouldBe(rope.charCodeAt(length - 1), last.charCodeAt(0));
        return rope;
    };
}
shouldBe(allocatedBy(ropesOf(256, letters, "A")) < 256 * count, true);
shouldBe(allocatedBy(ropesOf(257, letters, "A")) >= 257 * count, true);
shouldBe(allocatedBy(ropesOf(128, wideLetters, "\u3042")) < 256 * count, true);
shouldBe(allocatedBy(ropesOf(129, wideLetters, "\u3042")) >= 258 * count, true);
