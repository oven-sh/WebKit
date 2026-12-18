//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A loop that ends the search takes all it can up to the end of the subject, and what it reads is not counted. One that something behind it can fail still leaves a long search to the interpreter.

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: ${JSON.stringify(actual)?.slice(0, 200)} instead of ${JSON.stringify(expected)?.slice(0, 200)}`);
}

const pair = "\u{1f600}", lead = "\ud83d", trail = "\ude00";
for (const length of [1, 2, 3, 16, 17, 100]) {
    const a = "a".repeat(length), wide = "あ".repeat(length), pairs = pair.repeat(length);
    for (const [regExp, subject, expected] of [
        [/a*/, a, [0, a]],
        [/a*/, a + "b", [0, a]],
        [/xa*/, "bx" + a, [1, "x" + a]],
        [/x(a*)/, "bx" + a + "c", [1, "x" + a, a]],
        [/x(a*)(b*)c*/, "x" + a + "c", [0, "x" + a + "c", a, ""]],
        [/[a-c]+/, "-" + a, [1, a]],
        [/A+/i, "-" + a + "-", [1, a]],
        [/a*b/, a, null],
        [/a*b/, a + "b", [0, a + "b"]],
        [/\s*;/, a + " ".repeat(length) + ";", [length, " ".repeat(length) + ";"]],
        [/\s*;/, a + ";", [length, ";"]],
        [/ *;/, a + " ".repeat(length) + ";", [length, " ".repeat(length) + ";"]],
        [/(a*)a/, a, [0, a, a.slice(1)]],
        [/([a-c]*)a$/, "-" + a, [1, a, a.slice(1)]],
        [/a*?b/, a + "b", [0, a + "b"]],
        [/a{0,16}/, a, [0, a.slice(0, 16)]],
        [/(?:xa*)+/, "x" + a + "x" + a, [0, "x" + a + "x" + a]],
        [/(?:xa*|b)+c/, "x" + a + "bx" + a + "c", [0, "x" + a + "bx" + a + "c"]],
        [/x(?=(a*))/, "x" + a, [0, "x", a]],
        [/(?<=(a*))b/, a + "b", [length, "b", a]],
        [/(?<=x([a-c]*))b$/, "x" + a + "b", [length + 1, "b", a]],
        [/あ*/, wide, [0, wide]],
        [/x[぀-ゟ]*/, "x" + wide + "a", [0, "x" + wide]],
        [/\u{1f600}*/u, pairs, [0, pairs]],
        [/\u{1f600}*/u, pairs + lead, [0, pairs]],
        [/x[\u{1f600}-\u{1f610}a]*/u, "x" + pairs + a + trail, [0, "x" + pairs + a]],
        [/x.*/u, "x" + pairs + lead, [0, "x" + pairs + lead]],
        [/x[^a]*/u, "x" + pairs + trail, [0, "x" + pairs + trail]],
        [/x[^a]*/v, "x" + pairs, [0, "x" + pairs]],
        [/(?<=([\u{1f600}a]*))b/u, pairs + "b", [2 * length, "b", pairs]],
    ]) {
        const exec = () => {
            const match = regExp.exec(subject);
            return match && [match.index, ...match];
        };
        for (let i = 0; i < 3; ++i)
            shouldBe(exec(), expected, `${regExp} on ${length}`);
        shouldBe(regExp.test(subject), expected !== null, `${regExp} test() on ${length}`);
        shouldBe(subject.search(regExp), expected ? expected[0] : -1, `${regExp} search() on ${length}`);
        const sticky = new RegExp(regExp.source, regExp.flags + "y");
        sticky.lastIndex = expected ? expected[0] : 0;
        shouldBe(sticky.exec(subject)?.[0], expected?.[1], `${regExp} sticky on ${length}`);
    }
}

const matchesLeft = regExp => $vm.regExpMatchesBehindReadLimit(regExp);
const countsReads = matchesLeft(/a/) !== undefined && !jscOptions().useExecutableAllocationFuzz;
const run = "a".repeat(3000);

for (const [regExp, matches] of [[/\w+/g, 9000], [/(\w+)(\s*)/g, 9000], [/\w+|\W+/g, 18000], [/[;,]\s*/g, 3000]]) {
    const text = "some words, also ".repeat(3000);
    shouldBe(text.match(regExp).length, matches, `matches of ${regExp}`);
    if (countsReads)
        shouldBe(matchesLeft(regExp), 0, `${regExp} is not left`);
}

for (const [regExp, subject] of [
    [/a*(?=b)/, run],
    [/a*(?!a)b/, run],
    [/(a*)b?c/, run],
    [/(a*)(?:b|c)/, run],
    [/(?:a*|b)c/, run],
    [/(?:(a*)){1}c/, run],
    [/a*\b-/, run],
    [/a+$/, run + "b"],
    [/a*c|b*d/, run],
]) {
    regExp.test(subject);
    if (countsReads)
        shouldBe(matchesLeft(regExp) > 0, true, `${regExp} is left`);
}
