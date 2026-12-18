//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A lazy or greedy run that skips ahead and then fails hands over to the search for the next start, which has to find it wherever it stands.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: got ${actual}, expected ${expected}`);
}

// Each start, what it looks like, and what looks nearly like it.
const starts = [
    [/[<{&]x([^;]*?)\*\//, "{x", "{y"],
    [/[<{&#@]x([^;]*?)\*\//, "@x", "&-"],
    [/[<{&#@$%]([^;]*?)\*\//, "%", "+"],
    [/[A-Z]([^;]*?)\*\//, "Q", "@"],
    [/[A-Z]x([^;]*?)\*\//, "Qx", "Qy"],
    [/\d([^;]*?)\*\//, "7", ":"],
    [/\dx([^;]*?)\*\//, "7x", "7y"],
    [/[0-9a-f]{2}:([^;]*?)\*\//, "3f:", "3g:"],
    [/["'`]([^;]*?)\*\//, "'", "("],
    [/\s-([^;]*?)\*\//, " -", " +"],
    [/<!--([^;]*?)\*\//, "<!--", "<!-"],
    [/(?:http|file):([^;]*?)\*\//, "file:", "fire:"],
    [/(?:https|begin)([^;]*?)\*\//, "begin", "begun"],
    [/(?:abcd|bcde)([^;]*?)\*\//, "bcde", "abce"],
    [/(?:WARN|INFO|FAIL)([^;]*?)\*\//, "INFO", "INTO"],
];
const runs = ["", "qq", "q*q*q", "qqqqqqqqqqqq", "qqqqqqqqqqqqqqqq*qqqqqqqqqqqqqqqq*q"];
const lengths = [0, 1, 2, 3, 7, 14, 15, 16, 17, 18, 19, 31, 32, 33, 35, 47, 64, 100];

const startsWithGreedyRuns = starts.map(([regExp, ...rest]) => [new RegExp(regExp.source.replace("[^;]*?", "[^;]*")), ...rest]);

for (const [regExp, start, nearStart] of [...starts, ...startsWithGreedyRuns]) {
    const global = new RegExp(regExp.source, "g");
    for (const tail of ["", "tail", "a tail that is longer than one vector", "中"]) {
        for (const length of lengths) {
            const gap = "_".repeat(length);
            for (const run of runs) {
                // Runs that fail at the semicolon, each behind a gap, and then one that does not.
                const failed = gap + nearStart + gap + start + run + ";" + gap + start + "q".repeat(20) + ";" + gap;
                const text = failed + start + run + "*/" + tail;
                const match = regExp.exec(text);
                shouldBe(match && `${match.index}:${match[1]}`, `${failed.length}:${run}`, `${regExp} on ${JSON.stringify(text)}`);
                shouldBe(regExp.exec(failed + tail), null, `${regExp} on ${JSON.stringify(failed + tail)}`);

                const indices = Array.from((text + ";" + text).matchAll(global), match => match.index);
                shouldBe(indices.join(), `${failed.length},${text.length + 1 + failed.length}`, `${global} on ${JSON.stringify(text)} twice`);
            }
        }
    }
}
