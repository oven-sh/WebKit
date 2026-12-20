//@ requireOptions("--useZombieMode=1")
// What a replacer returns is written into the answer once, whatever it is: a flat string, a rope of any depth, a
// number (which gets no cell), or anything else that ToString accepts. Every loop that calls a replacer is checked
// against a loop written in JS.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: bad value: ${JSON.stringify(actual).slice(0, 120)}, expected ${JSON.stringify(expected).slice(0, 120)}`);
}

function shouldThrow(func, check, message) {
    let error;
    try {
        func();
    } catch (e) {
        error = e;
    }
    if (!error)
        throw new Error(`${message}: not thrown`);
    if (!check(error))
        throw new Error(`${message}: bad error: ${String(error)}`);
}

function rope(a, b) {
    return a + b;
}
noInline(rope);

function flat(string) {
    string.charCodeAt(0);
    return string;
}

// The answer of subject.replaceAll("!", replacer), by the steps of the specification.
function reference(subject, replacer, onlyFirst) {
    let answer = "";
    let end = 0;
    for (let position = subject.indexOf("!"); position !== -1; position = subject.indexOf("!", position + 1)) {
        answer += subject.slice(end, position) + String(replacer("!", position, subject));
        end = position + 1;
        if (onlyFirst)
            break;
    }
    return answer + subject.slice(end);
}

function subjectWith(matches, between) {
    let subject = "";
    for (let i = 0; i < matches; ++i)
        subject += between + "!";
    return flat(subject + between);
}

const loops = {
    "regexp": (subject, replacer) => subject.replace(/!/g, replacer),
    "regexp with a capture": (subject, replacer) => subject.replace(/(!)/g, (match, capture, position, string) => replacer(match, position, string)),
    "bound replacer": (subject, replacer) => subject.replace(/!/g, replacer.bind(null)),
    "string search": (subject, replacer) => subject.replaceAll("!", replacer),
    "regexp subclass": (subject, replacer) => subject.replace(new (class extends RegExp { })("!", "g"), replacer),
};
const singleLoops = {
    "regexp, one match": (subject, replacer) => subject.replace(/!/, replacer),
    "string search, one match": (subject, replacer) => subject.replace("!", replacer),
};

// A replacer is made anew for each check, so that one that keeps state starts from the same state.
const replacers = {
    "empty string": () => () => "",
    "literal": () => () => "%",
    "wide literal": () => () => "\u2603",
    "rope of two": () => (match, position) => rope("<" + position, match),
    "rope around the match": () => (match) => "<" + match + ">",
    "template of five": () => (match, position) => `<a href="${match}">${position}</a>`,
    "template of twelve": () => (match, position) => `<a href="${match}" b="${position}" c="${match}" d="${position}" e="${match}" f="${position}" g="${match}" h="${position}" i="${match}" j="${position}" k="${match}">${position}</a>`,
    "rope of forty strings": () => (match, position) => {
        let result = "";
        for (let i = 0; i < 20; ++i)
            result = rope(result, match + (position + i) % 10);
        return result;
    },
    "wide rope": () => (match, position) => rope("\u2603", position + match),
    "the match": () => (match) => match,
    "the subject": () => (match, position, string) => string,
    "integer": () => (match, position) => position,
    "negative integer": () => (match, position) => -position - 1,
    "large integer": () => (match, position) => position + 123456789,
    "double": () => (match, position) => position + 0.5,
    "constant double": () => () => 2.5,
    "integral double": () => (match, position) => position * 4294967296,
    "exponent": () => (match, position) => (position + 1) * 1e21,
    "NaN, infinities and -0": () => (match, position) => [NaN, Infinity, -Infinity, -0][position % 4],
    "true, false, null, undefined": () => (match, position) => [true, false, null, undefined][position % 4],
    "bigint": () => (match, position) => BigInt(position) * 12345678901234567890n,
    "object": () => (match, position) => ({ toString() { return rope("[", position + "]"); } }),
    "object that becomes a number": () => (match, position) => ({ valueOf() { return "no"; }, toString() { return position * 1.5; } }),
    "array": () => (match, position) => [position, match],
    "numbers and strings": () => (match, position) => position % 3 ? position : rope("s", match),
    "the same flat string": () => {
        const same = flat("x".repeat(70));
        return () => same;
    },
    "the same rope of two": () => {
        const same = rope("<span>", "</span>");
        return () => same;
    },
    "the same deep rope": () => {
        let same = "";
        for (let i = 0; i < 100; ++i)
            same = rope(same, String.fromCharCode(97 + i % 26));
        return () => same;
    },
    "forty ropes in turn": () => {
        const ropes = [];
        for (let i = 0; i < 40; ++i)
            ropes.push(rope("<" + i, ">"));
        let turn = 0;
        return () => ropes[turn++ % 40];
    },
    "a wide result after many narrow ones": () => {
        let calls = 0;
        return () => ++calls > 5000 ? "\u2603" : "n";
    },
    "two results that grow in turn": () => {
        let even = "";
        let odd = "";
        let calls = 0;
        return (match) => calls++ % 2 ? (odd += match + "o") : (even += match + "e");
    },
    "two deep ropes in turn": () => {
        let first = "";
        let second = "";
        for (let i = 0; i < 40; ++i) {
            first = rope(first, String.fromCharCode(97 + i % 26));
            second = rope(String.fromCharCode(65 + i % 26), second);
        }
        return (match, position) => position % 2 ? first : second;
    },
    "the last result and the match": () => {
        let last = "";
        return (match) => last += match + "-";
    },
    "the last result inside a new rope": () => {
        let last = "";
        return (match, position) => last = rope(rope("(", last), position + ")");
    },
    "a rope that a later call makes flat": () => {
        let held = [];
        return (match, position) => {
            for (const string of held)
                string.charCodeAt(0);
            const result = rope("r" + position, match);
            held.push(result);
            return result;
        };
    },
    "a collection in the call": () => (match, position) => {
        if (!(position % 5))
            gc();
        return rope("<" + position, match + ">");
    },
};

// Few and many matches (the results have inline storage for 16, the digits of numbers for 128 characters), 8-bit and
// 16-bit subjects, and subjects below and above the length at which a global regexp replace takes the string
// replace cache.
const subjects = [];
for (const matches of [0, 1, 2, 5, 16, 17, 40]) {
    subjects.push(subjectWith(matches, ""));
    subjects.push(subjectWith(matches, "ab"));
    subjects.push(subjectWith(matches, "\u3042"));
}
subjects.push(subjectWith(1, "x".repeat(300)));
subjects.push(subjectWith(3, "y".repeat(1500)));
subjects.push(subjectWith(20, "z".repeat(250)));

// So many matches that the results are written out in pieces (ReplacementResults::maxPendingResults is 4096): up to
// a piece, one more, and more than two pieces. A replacer that makes ever longer results is left out of these.
const subjectsOfManyMatches = [subjectWith(4095, ""), subjectWith(4096, "a"), subjectWith(4097, ""), subjectWith(8200, "\u3042"), subjectWith(9000, "ab")];
const replacersOfLongResults = new Set(["the last result and the match", "the last result inside a new rope", "two results that grow in turn", "a rope that a later call makes flat", "the subject", "a collection in the call", "rope of forty strings"]);

for (const [replacerName, makeReplacer] of Object.entries(replacers)) {
    for (const subject of replacersOfLongResults.has(replacerName) ? subjects : [...subjects, ...subjectsOfManyMatches]) {
        const expected = reference(subject, makeReplacer(), false);
        for (const [loopName, loop] of Object.entries(loops))
            shouldBe(loop(subject, makeReplacer()), expected, `${loopName}, ${replacerName}, subject of ${subject.length}`);
        const expectedFirst = reference(subject, makeReplacer(), true);
        for (const [loopName, loop] of Object.entries(singleLoops))
            shouldBe(loop(subject, makeReplacer()), expectedFirst, `${loopName}, ${replacerName}, subject of ${subject.length}`);
    }
}

// A throw from ToString of the result of the third call is the throw of replace(), and no later call is made.
for (const [loopName, loop] of Object.entries(loops)) {
    for (const subject of [subjectWith(5, "ab"), subjectWith(5, "y".repeat(1500))]) {
        let calls = 0;
        const replacer = () => {
            const call = ++calls;
            return {
                toString() {
                    if (call === 3)
                        throw new Error("third");
                    return rope("ok", String(call));
                },
            };
        };
        // The string replace cache finds every match before the first call, so it makes the same three calls.
        shouldThrow(() => loop(subject, replacer), (error) => error.message === "third", loopName);
        shouldBe(calls, 3, loopName);
        shouldThrow(() => loop(subject, () => Symbol()), (error) => error instanceof TypeError, loopName);
    }
}

// An answer that is longer than a string can be is an out of memory error, after the last call. Nothing of that
// length is allocated, also where the results are written out in pieces.
// (The loop for a subclass of RegExp appends to a buffer as it goes, so it is left out: it would fill the memory first.)
{
    const large = flat("x".repeat(1 << 20));
    for (const matches of [2100, 5000]) {
        const subject = subjectWith(matches, "");
        for (const [loopName, loop] of Object.entries(loops)) {
            if (loopName === "regexp subclass")
                continue;
            let calls = 0;
            shouldThrow(() => loop(subject, () => (++calls, large)), (error) => error instanceof RangeError, loopName);
            shouldBe(calls, matches, loopName);
            shouldThrow(() => loop(subject, () => rope(large, large)), (error) => error instanceof RangeError, loopName);
        }
    }
}

// One match in a long subject: the answer is a rope of the part before, the result and the part after.
{
    const before = "b".repeat(300);
    const after = "a".repeat(300);
    const subject = flat(before + "!" + after);
    for (const loop of [...Object.values(loops), ...Object.values(singleLoops)]) {
        shouldBe(loop(subject, (match) => rope("<", match + ">")), before + "<!>" + after, "one match");
        shouldBe(loop(subject, () => 12345.5), before + "12345.5" + after, "one match");
        shouldBe(loop(subject, () => "\u2603"), before + "\u2603" + after, "one match");
        shouldBe(loop(subject, () => ""), before + after, "one match");
        shouldBe(loop(flat("!" + after), () => 7), "7" + after, "one match");
        shouldBe(loop(flat(before + "!"), () => 7), before + "7", "one match");
    }
}
