//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A lazy run whose end never comes, tried from each place of a long row. What one attempt has found out about the rest of the row holds for the next, though the row has no place where the end could begin.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

for (const length of [5, 8, 9, 17, 100, 700, 5000, 20000]) {
    const row = "(".repeat(length);
    for (const regExp of [/^[^@]*\(.*?\)@/, /^(?:([^@]*)(?:\((.*?)\))?@)?x/, /^[^@]*\(.*?\)+@/, /^[^@]*\((?:.*?\)){1,2}@/, /^[^@]*\(.{3,}?\)@/, /^[^@]*\([^;]*?\)[@;]/]) {
        shouldBe(regExp.exec(row), null, `${regExp}, length ${length}`);
        shouldBe(regExp.exec(row + "あ"), null, `${regExp}, 16-bit, length ${length}`);
    }

    // The end comes after all, or the row is cut.
    shouldBe(/^[^@]*\(.*?\)@/.exec(row + ")@")[0].length, length + 2, `one end, length ${length}`);
    shouldBe(/^[^@]*\((.*?)\)@/.exec(row + ")x)@")[1], ")x", `second end, length ${length}`);
    shouldBe(/^[^@]*\((.*?)\)@/.exec(row + ")\n)@"), null, `behind a line, length ${length}`);
    shouldBe(/^[^@]*\((.*?)\)@/.exec(row + "\n" + row + "a)@")[1], "a", `second row, length ${length}`);
    shouldBe(/^[^@]*\((.*?)\)@/.exec(row + ")b\n" + row + "ab)@")[1], "ab", `second row behind an end, length ${length}`);
}

// Turns that take nothing, and turns that are counted.
for (const length of [5, 9, 300]) {
    const row = "(".repeat(length);
    shouldBe(/^(?:\(*?(?:.*?\))?)*?@/.exec(row), null, `turns that may take nothing, length ${length}`);
    shouldBe(/^(?:[^@]*?\((.*?)\)){2}@/.exec(row + ")" + row + "a)@")[1], row.slice(1) + "a", `two turns, length ${length}`);
    shouldBe(/^(?:[^@]*\((.*?)\)){2,4}@/.exec(row + "a)" + row + "b)@")[1], "b", `two to four turns, length ${length}`);
}
