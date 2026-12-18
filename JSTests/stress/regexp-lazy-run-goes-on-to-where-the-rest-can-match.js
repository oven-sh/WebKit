//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// The compiled code of a lazy run looks for the next place where the rest of the pattern can match, or where the run has to end.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: got ${actual}, expected ${expected}`);
}

// The answer of /a(run*?)(rest)/, found one place after another.
function search(text, takes, matchRest) {
    for (let start = 0; start < text.length; ++start) {
        if (text[start] !== "a")
            continue;
        for (let end = start + 1; end <= text.length; ++end) {
            const length = matchRest(text, end);
            if (length >= 0)
                return `${start}:${text.slice(start + 1, end)}:${text.slice(end, end + length)}`;
            if (end === text.length || !takes(text[end]))
                break;
        }
    }
    return "null";
}

const answer = match => match ? `${match.index}:${match[1]}:${match[2]}` : "null";
const fixed = rest => (text, at) => text.startsWith(rest, at) ? rest.length : -1;
const classBehind = (members, rest) => (text, at) => at < text.length && members.includes(text[at]) && text.startsWith(rest, at + 1) ? rest.length + 1 : -1;
const notLineEnd = character => !"\n\r  ".includes(character);

const cases = [
    [/a([^]*?)(-->)/, () => true, fixed("-->")],
    [/a([\s\S]*?)(-)/, () => true, fixed("-")],
    [/a([^]*?)([xy]z)/, () => true, classBehind("xy", "z")],
    [/a(.*?)(-->)/, notLineEnd, fixed("-->")],
    [/a(.*?)(\n)/, notLineEnd, fixed("\n")],
    [/a([^;]*?)([xy]z)/, character => character !== ";", classBehind("xy", "z")],
    [/a([^\n]*?)(\s-)/, character => character !== "\n", classBehind(" \n", "-")],
    [/a([^;]*?)(-->)/, character => character !== ";", fixed("-->")],
    [/a([^-]*?)(-)/, character => character !== "-", fixed("-")],
    [/a([^]*?)(中)/, () => true, fixed("中")],
    [/a(\w*?)(:)/, character => /\w/.test(character), fixed(":")],
];

const fillings = ["q".repeat(80), "q-".repeat(40), "q;q\n".repeat(20), "x y".repeat(27), "a-".repeat(40)];
const ends = ["", "-", "-->", "--->", "xz", "yyz", " -", "\n-", ":", "中", "-->tail"];
for (const [regExp, takes, matchRest] of cases) {
    for (const filling of fillings) {
        for (const length of [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 14, 15, 16, 17, 18, 31, 32, 33, 34, 63, 64, 65]) {
            for (const end of ends) {
                for (const front of ["a", "ba", "aqq;a"]) {
                    const text = front + filling.slice(0, length) + end;
                    shouldBe(answer(regExp.exec(text)), search(text, takes, matchRest), `${regExp} on ${JSON.stringify(text)}`);
                }
            }
        }
    }
}

// A place where the run has to end, at each distance from its start.
for (let length = 20; length < 50; ++length) {
    for (let place = 0; place <= length; ++place) {
        const text = "a" + "q".repeat(place) + ";" + "q".repeat(length - place) + "xz";
        shouldBe(/a[^;]*?[xy]z/.exec(text), null, text);
        shouldBe(/a[^;]*?[xy]z/.exec(text.replace(";", "q")).index, 0, text);
        shouldBe(/a[^]*?[xy]z/.exec(text)[0], text, text);
    }
}

shouldBe(/<!--[^\n]*?\s-/.exec("<!--xxxxzz\nzz -"), null, "a line end in front of the rest");
shouldBe(/<!--[^\n]*?\s-/.exec("<!--xxxxzzzz -")[0], "<!--xxxxzzzz -", "no line end in front of the rest");

// Loops over all matches, and back into the run from behind.
const comments = "<!-- one --><!---->- <!-- two - three -- four --> <!-- open ---";
shouldBe(JSON.stringify(comments.match(/<!--[^]*?-->/g)), JSON.stringify(["<!-- one -->", "<!---->", "<!-- two - three -- four -->"]), "comments");
shouldBe(comments.replace(/<!--([^]*?)-->/g, "[$1]"), "[ one ][]- [ two - three -- four ] <!-- open ---", "replaced comments");
shouldBe(JSON.stringify(/(?:([^]*?)-)+x/.exec("lorem-ipsum-dolor-x")), JSON.stringify(["lorem-ipsum-dolor-x", "dolor"]), "captures of the last turn");
shouldBe(JSON.stringify(/(?=([^]*?-))([^]*?)-y/.exec("lorem-ipsum-dolor-y")), JSON.stringify(["lorem-ipsum-dolor-y", "lorem-", "lorem-ipsum-dolor"]), "a run in a lookahead");
shouldBe(/([^]*?)-->$/.exec("lorem --> ipsum -->")[1], "lorem --> ipsum ", "a later end");
const sticky = /[^]*?;/y;
sticky.lastIndex = 3;
shouldBe(sticky.exec("lorem; ipsum;")[0] + sticky.lastIndex, "em;6", "sticky");

// A run in a lookahead that fails at every start of a long text has to come to an end.
shouldBe(/(?=[^]*?;)q/.exec("w".repeat(30000)), null, "a lookahead that fails at every start");
