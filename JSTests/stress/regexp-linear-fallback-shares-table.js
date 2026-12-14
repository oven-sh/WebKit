//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("evicted", "--regExpLinearMemoryLimit=0")

// The matches of a search share a table of its subject. It must answer for no other.

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

const count = 1000;
const run = "a".repeat(count);
const regExp = /a*b|(a)/g;
function endOfMatch(subject, start) {
    regExp.lastIndex = start;
    return (start & 1 ? regExp.test(subject) : regExp.exec(subject)) ? regExp.lastIndex : -1;
}

// More subjects of one length than there are tables, in both widths.
const subjects = ["-", "b", "あ", "+", "=", "~", "b", "!"].map(end => run + end);
for (const searches of [2, 3, subjects.length]) {
    for (let start = 0; start < 100; ++start) {
        for (const subject of subjects.slice(0, searches))
            shouldBe(endOfMatch(subject, start), subject.endsWith("b") ? count + 1 : start + 1, `interleaved from ${start}`);
    }
}

// A new string where the subject of an abandoned search was.
for (const end of "-b-b") {
    (function() {
        const subject = run + end;
        for (let start = 0; start < 100; ++start)
            shouldBe(endOfMatch(subject, start), end === "b" ? count + 1 : start + 1, `after a collection from ${start}`);
    })();
    fullGC();
}

shouldBe(run.replace(regExp, () => "aab-a".replace(regExp, "[$1]")), "[]-[a]".repeat(count), "nested");
shouldBe("123".repeat(count).replace(/\B(?=(\d{3})+(?!\d))/g, "[$1]"), "123[123]".repeat(count - 1) + "123", "captures of a lookahead");
shouldBe(`x${run}`.replace(/(?<=(x)(a*))a/g, (_, x, before) => x + before.length), "x" + Array.from(run, (_, i) => "x" + i).join(""), "captures of a lookbehind");
shouldBe("word ".repeat(count).match(/(\w+\s?)+:|\w+/g).length, count, "every match over budget");
