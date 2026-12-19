// A group that a back reference names stands in a repeated group. The table of failed searches has a row for every place where the group can begin, so a search of a long subject must not go on with it for as long as it takes.

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(`${what}: expected ${expected} but got ${actual}`);
}

// The validation makes each search without a table too, and the four that have no match then take every turn that they may.
const lengths = jscOptions().validateRegExpFlatProgram ? [200] : [200, 1000, 4000, 8000];

// The first four have no match.
for (const length of lengths) {
    const letters = "a".repeat(length);
    shouldBe(/^(?:(a*)c?)*\1bd/.test(letters + "bcxbd"), false, `greedy, ${length}`);
    shouldBe(/^(?:(a*)c?)*?\1bd/.test(letters + "bcxbd"), false, `lazy, ${length}`);
    shouldBe(/^(?:(a+)c?)*\1bd/.test(letters + "bcxbd"), false, `one at least, ${length}`);
    shouldBe(/^(?:(a*)c?)*(?:\1x|bd)/.test(letters + "bcxbd"), false, `in an alternative, ${length}`);
    shouldBe(/^(?:(a*)c?)*\1bd/.exec(letters + "bd")[0].length, length + 2, `match, ${length}`);
}

// Without the table, these matches were not found.
for (const length of [64, 255])
    shouldBe(/a(?:((?:a*?))(?=\1))+$/m.exec("a".repeat(length))?.index, length - 1, `in front of itself, ${length}`);
shouldBe(/(?:((?:a|b){0,8}|.{2,})\1+?){2,}(?:\1)?$/.exec("ab".repeat(127) + "b")?.[0].length, 254, "twice or more often");
