// A match that takes the JIT more steps than Yarr::matchLimit is made again with a table of the searches that have failed, which decides these in time linear in the length of the subject.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const overlapping = "ba".repeat(60) + "x";
shouldBe(overlapping.search(/(?:(?!ad)(?:a|b|.))*^/), 0, "overlapping alternatives");
shouldBe(/(?:(?!ad)(?:a|b|.))*^/.test(overlapping), true, "overlapping alternatives, tested");
shouldBe(overlapping.search(/(?<n>(?:(?!(?:a|bc)d)(?:a|b|.))*)(?:(?=[ab])(?!\w)\S)?^(b|)/), 0, "overlapping alternatives in a group");
const groups = /(?<n>(?:(?!(?:a|bc)d)(?:a|b|.))*)(?:(?=[ab])(?!\w)\S)?^(b|)/.exec(overlapping);
shouldBe(JSON.stringify([...groups]), '["b","","b"]', "groups");
shouldBe(("x".repeat(15000) + "<").replace(/(?:(?!a|b)\w)*$/i, "[$&]").slice(-4), "x<[]", "run in front of the end");
shouldBe(/((?:(?![ab]).)*)$/iv.test("- ".repeat(8000) + "a"), true, "group in front of the end");
shouldBe(("一".repeat(15000) + "<").search(/(?:(?!a|b)[^<])*$/), 15001, "16-bit subject");

// The table of these takes more memory with the rows that keep runs linear than without them. They end, and soon.
shouldBe(/(?=(a+)+b)a/.test("a".repeat(3000000)), false, "runs in a lookahead");
shouldBe(/(?=(?:[^b]+)+b)a/u.test("a\u{1f600}".repeat(150000)), false, "runs over surrogate pairs in a lookahead");
