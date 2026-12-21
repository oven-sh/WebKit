//@ requireOptions("--useZombieMode=1")
// The result of each replacer call is written into the result buffer as a JSString cell.
// A rope result is not resolved into a StringImpl of its own first. This drives every
// replacer loop: the global regexp loop with a JS function, the generic call loop (bound
// and host callables, and the non-global regexp), and the string search loops.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value: ${JSON.stringify(actual)}, expected ${JSON.stringify(expected)}`);
}

function shouldThrow(func, message) {
    let error;
    try {
        func();
    } catch (e) {
        error = e;
    }
    if (!error)
        throw new Error("not thrown");
    if (String(error) !== message)
        throw new Error(`bad error: ${String(error)}`);
}

function rope(a, b) {
    return a + b;
}
noInline(rope);

// A replacer whose result is a rope.
function ropeReplacer(match, offset) {
    return rope("<" + offset, match + ">");
}

// A replacer whose result is a 16-bit string.
function wideReplacer(match) {
    return rope("\u2603", match);
}

// A replacer whose result is long enough for the result to become a rope itself.
function longReplacer(match) {
    return rope("x".repeat(200), match + "y".repeat(200));
}

const bound = ropeReplacer.bind(null);

function checkAllLoops(subject, regexp, search, replacer, expected) {
    shouldBe(subject.replace(regexp, replacer), expected);
    shouldBe(subject.replaceAll(regexp, replacer), expected);
    shouldBe(subject.replace(regexp, replacer.bind(null)), expected);
    shouldBe(subject.replaceAll(regexp, replacer.bind(null)), expected);
    shouldBe(subject.replaceAll(search, replacer), expected);
}

for (let i = 0; i < testLoopCount; ++i) {
    checkAllLoops("a-b-c", /-/g, "-", ropeReplacer, "a<1->b<3->c");
    checkAllLoops("a-b-c", /-/g, "-", wideReplacer, "a\u2603-b\u2603-c");
    checkAllLoops("\u3042-\u3044", /-/g, "-", ropeReplacer, "\u3042<1->\u3044");
    checkAllLoops("\u3042-\u3044", /-/g, "-", wideReplacer, "\u3042\u2603-\u3044");
    checkAllLoops("---", /-/g, "-", ropeReplacer, "<0-><1-><2->");
    checkAllLoops("a-b-c", /-/g, "-", () => "", "abc");

    // One match in a short string, and one match in a long string: the latter builds a rope of
    // left part, replacement and right part.
    shouldBe("my-file(1)-copy.jpg".replace(/[()]/g, ropeReplacer), "my-file<7(>1<9)>-copy.jpg");
    const long = "x".repeat(300) + "-" + "y".repeat(300);
    shouldBe(long.replace(/-/g, ropeReplacer), "x".repeat(300) + "<300->" + "y".repeat(300));
    shouldBe(long.replace(/-/g, wideReplacer), "x".repeat(300) + "\u2603-" + "y".repeat(300));
    shouldBe(long.replace("-", ropeReplacer), "x".repeat(300) + "<300->" + "y".repeat(300));
    shouldBe(long.replace(/-/, longReplacer).length, 300 + 401 + 300);

    // Non-global regexp and single string search.
    shouldBe("a-b-c".replace(/-/, ropeReplacer), "a<1->b-c");
    shouldBe("a-b-c".replace(/-/, wideReplacer), "a\u2603-b-c");
    shouldBe("a-b-c".replace("-", ropeReplacer), "a<1->b-c");
    shouldBe("a-b-c".replace("-", wideReplacer), "a\u2603-b-c");

    // Captures, with the generic call loop as well.
    shouldBe("a1b22".replace(/(\d)(\d)?/g, (m, a, b, offset) => rope(String(b), a + offset)), "aundefined11b223");
    shouldBe("a1b22".replace(/(\d)(\d)?/g, ((m, a, b, offset) => rope(String(b), a + offset)).bind(null)), "aundefined11b223");
    shouldBe("a1b22".replace(/(?<d>\d)/g, (m, d, offset, string, groups) => rope(groups.d, "!")), "a1!b2!2!");
}

// More matches than the inline storage of the result list, with a GC inside the replacer. Zombie
// mode (see the directive above) scribbles over a dead cell, so a result the list does not keep
// alive is caught at the splice.
{
    const subject = "a".repeat(40);
    let expected = "";
    for (let i = 0; i < 40; ++i)
        expected += "<" + i + "a>";
    const replacer = (match, offset) => {
        if (offset % 7 === 0)
            gc();
        return rope("<" + offset, match + ">");
    };
    shouldBe(subject.replace(/a/g, replacer), expected);
    shouldBe(subject.replace(/a/g, replacer.bind(null)), expected);
    shouldBe(subject.replaceAll("a", replacer), expected);
    // With a capture, the regexp loops take their capture path, and the string replace cache path
    // takes its general loop.
    shouldBe(subject.replace(/(a)/g, (match, capture, offset) => {
        if (offset % 7 === 0)
            gc();
        return rope("<" + offset, capture + ">");
    }), expected);
}

// The same cell returned for every match: a rope of two strings is made flat when it is returned
// again, a rope of many strings when it is returned first. Both survive a GC between the matches.
{
    const shallow = rope("<", ">");
    let deep = "";
    for (let i = 0; i < 100; ++i)
        deep = rope(deep, String.fromCharCode(97 + (i % 26)));
    const subject = "a".repeat(20);
    for (const result of [shallow, deep]) {
        const expected = result.repeat(20);
        const replacer = (match, offset) => {
            if (offset % 5 === 0)
                gc();
            return result;
        };
        shouldBe(subject.replace(/a/g, replacer), expected);
        shouldBe(subject.replace(/(a)/g, replacer), expected);
        shouldBe(subject.replace(/a/g, replacer.bind(null)), expected);
        shouldBe(subject.replaceAll("a", replacer), expected);
        shouldBe(subject.replace(/a/, replacer), result + "a".repeat(19));
        shouldBe(subject.replace("a", replacer), result + "a".repeat(19));
    }
}

// A result that is an object: its toString runs once per match, in match order, and a throw
// from it discards the partial result.
{
    const log = [];
    const replacer = (match, offset) => ({
        toString() {
            log.push(offset);
            return rope("[", offset + "]");
        },
    });
    shouldBe("a-b-c-d".replace(/-/g, replacer), "a[1]b[3]c[5]d");
    shouldBe("a-b-c-d".replace(/-/g, replacer.bind(null)), "a[1]b[3]c[5]d");
    shouldBe("a-b-c-d".replaceAll("-", replacer), "a[1]b[3]c[5]d");
    shouldBe(log.join(","), "1,3,5,1,3,5,1,3,5");

    const throwing = (match, offset) => ({
        toString() {
            if (offset === 3)
                throw new Error("toString at " + offset);
            return "x";
        },
    });
    shouldThrow(() => "a-b-c-d".replace(/-/g, throwing), "Error: toString at 3");
    shouldThrow(() => "a-b-c-d".replace(/-/g, throwing.bind(null)), "Error: toString at 3");
    shouldThrow(() => "a-b-c-d".replaceAll("-", throwing), "Error: toString at 3");
    shouldThrow(() => "a-b-c-d".replace(/-/g, () => Symbol()), "TypeError: Cannot convert a symbol to a string");
}

// A replacer that returns the match itself, and one that returns the subject, keep the cells alive
// through the splice.
shouldBe("a-b".replace(/-/g, (match) => match), "a-b");
shouldBe("a-b".replace(/-/g, (match, offset, string) => string), "aa-bb");

// Which results are still ropes after the call. A rope that is made for a match is written from its strings and
// stays a rope. A rope that is likely to be copied again is made flat when it is returned.
// A collection that sees a rope between its making and its return makes it one of the second kind. So a replacer
// here allocates nothing after its result, and a check asks for some rope among the results, not for a rope each.
{
    const loops = [
        (replacer) => "a-b-c-d-e-f".replace(/-/g, replacer),
        (replacer) => "a-b-c-d-e-f".replace(/(-)/g, (match, capture, offset, string) => replacer(match, offset, string)),
        (replacer) => "a-b-c-d-e-f".replace(/-/g, replacer.bind(null)),
        (replacer) => "a-b-c-d-e-f".replaceAll("-", replacer),
        (replacer) => ("a-b-c-d-e-f" + ".".repeat(5000)).replace(/-/g, replacer),
        (replacer) => ("a-b-c-d-e-f" + ".".repeat(5000)).replace(/(-)/g, (match, capture, offset, string) => replacer(match, offset, string)),
    ];
    const chain = (count) => {
        let result = rope("s", "0");
        for (let i = 1; i < count; ++i)
            result = rope(result, String(i % 10));
        return result;
    };
    // The results of the five calls of one replace().
    const results = ["", "", "", "", ""];
    let count = 0;
    const keeping = (make) => {
        count = 0;
        return (match, offset) => results[count++] = make(match, offset);
    };
    const ropesAmongResults = () => {
        shouldBe(count, 5);
        return results.filter(isRope).length;
    };
    for (const loop of loops) {
        // Made for the match: of two strings, around the match, and of as many strings as are walked (8 strings and
        // the 7 ropes that join them).
        loop(keeping((match, offset) => rope("<" + offset, ">")));
        shouldBe(ropesAmongResults() > 0, true);
        loop(keeping((match) => "<" + match + ">"));
        shouldBe(ropesAmongResults() > 0, true);
        loop(keeping(() => chain(7)));
        shouldBe(ropesAmongResults() > 0, true);

        // A rope of more strings than that.
        loop(keeping(() => chain(8)));
        shouldBe(ropesAmongResults(), 0);
        loop(keeping(() => chain(40)));
        shouldBe(ropesAmongResults(), 0);

        // A rope that the result before it is a part of: not every result stays a rope.
        let last = "x";
        loop(keeping((match) => last = rope(last, match)));
        shouldBe(ropesAmongResults() > 0, true);
        shouldBe(ropesAmongResults() < 5, true);

        // The same rope again, and three ropes in turn for five matches. The third one is returned once: it stays a
        // rope unless a collection saw it, so nothing is said about it.
        const same = rope("<", "same>");
        loop(() => same);
        shouldBe(isRope(same), false);
        const three = [rope("<", "one>"), rope("<", "two>"), rope("<", "three>")];
        let turn = 0;
        loop(() => three[turn++ % 3]);
        shouldBe(isRope(three[0]) || isRope(three[1]), false);

        // A substring that is returned again, as a replacer does that looks the match up in the pieces of a split().
        const piece = "<the substring>, and more".slice(0, 15);
        loop(() => piece);
        shouldBe(isRope(piece), false);

        // A rope that a collection has seen.
        const old = rope("<", "old>");
        gc();
        shouldBe(isRope(old), true);
        let calls = 0;
        shouldBe(loop(() => ++calls === 1 ? old : "").includes("<old>"), true);
        shouldBe(isRope(old), false);
    }
}
