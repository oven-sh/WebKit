//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A greedy run of a character class may look for its end many characters at a time. It has to end at the first character outside the class, at its limit, or at the end
// of the subject, and give characters back as before.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected}, got ${actual}`);
}

const classes = [
    ["[^\"]", c => c !== "\""],
    ["[^;,]", c => c !== ";" && c !== ","],
    ["[A-Za-z0-9+\\/]", c => /^[A-Za-z0-9+\/]$/.test(c)],
    ["[a-z0-9-]", c => /^[a-z0-9-]$/.test(c)],
    ["[^\\n]", c => c !== "\n"],
    ["[\\x00-\\x7f]", c => c < "\x80"],
    ["[^]", () => true],
];
const limits = [[0, Infinity], [1, Infinity], [0, 31], [1, 32], [0, 40], [1, 76], [5, 76], [0, 253], [64, 64]];
const ends = ["\"", ";", "\n", "=", "\xe9", "中", ""];
const lengths = [0, 1, 4, 7, 8, 9, 15, 16, 17, 18, 24, 31, 32, 33, 39, 40, 41, 47, 48, 63, 64, 65, 75, 76, 77, 78, 92, 93, 200, 252, 253, 254, 300];

const subjects = [];
for (const length of lengths) {
    for (const end of ends)
        subjects.push("<" + "q".repeat(length) + end + "xq");
    subjects.push("<" + "q".repeat(length));
}

function longestRun(subject, isMember, limit) {
    let count = 0;
    while (count < limit && 1 + count < subject.length && isMember(subject[1 + count]))
        ++count;
    return count;
}

for (const [source, isMember] of classes) {
    for (const [least, greatest] of limits) {
        const quantifier = greatest === Infinity ? (least ? "+" : "*") : `{${least},${greatest}}`;
        const alone = new RegExp(`<(${source}${quantifier})`);
        const givesBack = new RegExp(`<(${source}${quantifier})q`);
        const toTheEnd = new RegExp(`^<(${source}${quantifier})$`);
        const afterwards = new RegExp(`<${source}${quantifier}(.?)`, "s");
        for (const subject of subjects) {
            const run = longestRun(subject, isMember, greatest);
            const name = `${source}${quantifier} on ${JSON.stringify(subject)}`;

            let match = alone.exec(subject);
            shouldBe(match ? match[1].length : -1, run >= least ? run : -1, name);

            match = afterwards.exec(subject);
            shouldBe(match ? match[1] : null, run >= least ? subject.charAt(1 + run) : null, `${name}, the next character`);

            let kept = run;
            while (kept >= least && subject[1 + kept] !== "q")
                --kept;
            match = givesBack.exec(subject);
            shouldBe(match ? match[1].length : -1, kept >= least ? kept : -1, `${name}, then q`);

            shouldBe(toTheEnd.test(subject), run >= least && 1 + run === subject.length, `${name}, to the end`);
        }
    }
}

// Lines of a limited length, as in base64.
const line = "QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVphYmNkZWZnaGlqa2xtbm9wcXJzdHV2d3h5ejAx";
const lines = /^-+\n((?:[A-Za-z0-9+\/]{1,76}\n)*[A-Za-z0-9+\/]{1,76}={0,2})\n-+$/;
for (const length of [1, 8, 16, 17, 64, 72]) {
    for (const count of [1, 2, 20]) {
        const body = Array(count).fill(line.slice(0, length)).join("\n");
        for (const padding of ["", "=", "=="])
            shouldBe(lines.exec(`---\n${body}${padding}\n---`)?.[1], body + padding, `${count} lines of ${length}`);
        shouldBe(lines.test(`---\n${body}===\n---`), false, `${count} lines of ${length}, padded too much`);
        shouldBe(lines.test(`---\n${body}\xe9\n---`), false, `${count} lines of ${length} with another character`);
    }
}
shouldBe(lines.test(`---\n${"A".repeat(76)}\n---`), true, "a line as long as the limit");
shouldBe(lines.test(`---\n${"A".repeat(77)}\n---`), false, "a line longer than the limit");

// Runs that end a little in front of the end of the subject and of their limit, and at both.
for (const wide of ["", "\u4e2d"]) {
    for (let behind = 0; behind <= 18; ++behind) {
        for (const length of [17, 30, 40, 58, 76]) {
            const subject = `${wide}<${"q".repeat(length)}${behind ? ";" : ""}${"r".repeat(Math.max(behind - 1, 0))}`;
            for (const limit of [32, 40, 58, 76, 94]) {
                const name = `limit ${limit}, run of ${length}, ${behind} behind it, ${wide ? "16" : "8"} bits`;
                shouldBe(new RegExp(`<([^;]{0,${limit}})`).exec(subject)[1].length, Math.min(length, limit), name);
                shouldBe(new RegExp(`<([a-z]{1,${limit}})`).exec(subject)[1].length, Math.min(length, limit), name);
                shouldBe(new RegExp(`<[a-z]{1,${limit}}$`).test(subject), !behind && length <= limit, `${name}, to the end`);
            }
        }
    }
}

// Runs in a repeated group that a later part of the pattern goes back through.
for (const length of [1, 16, 17, 39, 40, 41, 60]) {
    const part = "q".repeat(length);
    for (const count of [1, 2, 5]) {
        const text = `${part}.`.repeat(count);
        shouldBe(/^(?:[a-z0-9]{1,40}\.)+x/.test(text + "y"), false, `${count} parts of ${length}, then y`);
        shouldBe(/^(?:[a-z0-9]{1,40}\.)+x/.test(text + "x"), length <= 40, `${count} parts of ${length}, then x`);
        shouldBe(/^(?:[a-z0-9]{1,40}\.)+q{3}\./.exec(text + "qqq.")?.[0].length, length <= 40 ? text.length + 4 : undefined, `${count} parts of ${length}, then a part given back`);
    }
}

// Many limited runs in a row.
const long = "a".repeat(100000);
shouldBe(/^(?:[a-z0-9-]{1,76})*$/.test(long), true, "runs in a row");
shouldBe(long.match(/[a-z0-9-]{1,76}/g).length, Math.ceil(long.length / 76), "matches in a row");
