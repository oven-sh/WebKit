//@ requireOptions("--forceDiskCache=0")
// $vm doesn't have a source provider that can cache to disk. Skip that testing configuration.

function shouldBe(actual, expected) {
    actual = JSON.stringify(actual);
    expected = JSON.stringify(expected);
    if (actual !== expected)
        throw new Error(`bad value: ${actual}, expected: ${expected}`);
}

const run = $vm.runStringThatEncodesCharacters;
globalThis.strings = strings => [[...strings], [...strings.raw]];

// What is written, and the text that stands for it.
const texts = [
    ["\u00e9", "\\u{00000e9}"],
    ["\u0080\u00ff\u0100\uffff", "\\u{0000080}\\u{00000ff}\\u{0000100}\\u{000ffff}"],
    ["\u{10000}\u{1f600}\u{10ffff}", "\\u{0010000}\\u{001F600}\\u{010ffff}"],
    ["\ud800a\udc00", "\\u{000d800}a\\u{000dc00}"],
    ["a\u2028b\u2029c", "a\\u{0002028}b\\u{0002029}c"],
    ["\\\u00e9\\\u{1f600}", "\\u{0000000e9}\\u{00001f600}"],
    ["a\\\u2028b\\\u2029c", "a\\u{000002028}b\\u{000002029}c"],
    ["$\\\u2028{a}", "$\\u{000002028}{a}"],
    ["$\u00e9{a}", "$\\u{00000e9}{a}"],
    ["\\\\\u00e9", "\\\\\\u{00000e9}"],
    ["\\\\\\\u00e9", "\\\\\\u{0000000e9}"],
    ["\\x\u00e9\\u\u00e9\\u{\u00e9", "\\x\\u{00000e9}\\u\\u{00000e9}\\u{\\u{00000e9}"],
    ["\r\n\u00e9\r\\\r\n", "\r\n\\u{00000e9}\r\\\r\n"],
    ["\\u{00000e9}", "\\u{00000000e9}"],
    ["\\u{0000000e9}", "\\u{0000000000e9}"],
    ["\\u{000002028}", "\\u{000000002028}"],
    ["\\u{00000000e9}", "\\u{00000000000e9}"],
    ["\\u{1234567}", "\\u{0001234567}"],
];

// These stand for themselves.
for (const text of [
    "\\u{e9}", "\\u{0e9}", "\\u{0000e9}", "\\u{000000e9}", "\\u00e9", "\\xe9",
    "\\\\u{00000e9}", "\\\\\\\\u{00000e9}", "u{00000e9}", "\\u{00000e9", "\\u{00000e9 }", "\\u{00000g9}", "\\U{00000e9}",
    "\\u{0000060}", "\\u{000005c}", "\\u{000007f}", "\\u{00000000a}", "\\u{0110000}", "\\u{0ffffffff}", "\\u{1000000}", "\\u{0010000000}",
])
    texts.push([text, text]);

for (const [written, encoded] of texts) {
    for (const wide of ["", "/* \u3042 */"]) {
        const around = [
            text => `(function () { return strings\`${text}\`; })`,
            text => `(() => strings\`a${text}\${1}${text}\${2}b\`)`,
            text => `(function () { return (function () { return strings\`${text}\`; })(); })`,
            text => `(function (a = strings\`${text}\`) { return a; })`,
            text => `({ method() { return strings\`${text}\`; } }).method`,
        ];
        for (const make of around) {
            const [actual, expected] = [run(wide + make(encoded)), (0, eval)(make(written))];
            shouldBe(actual(), expected());
            shouldBe(actual.toString(), expected.toString());
        }

        const makeClass = text => `(class { static a = strings\`${text}\`; b = strings\`${text}\`; })`;
        const [actual, expected] = [run(wide + makeClass(encoded)), (0, eval)(makeClass(written))];
        shouldBe([actual.a, new actual().b, actual.toString()], [expected.a, new expected().b, expected.toString()]);

        const comment = text => `(function () { /* ${text} */ })`;
        shouldBe(run(wide + comment(encoded)).toString(), (0, eval)(comment(written)).toString());
    }
}

for (const [written, encoded] of [
    ["/\\u{00000e9}/u", "/\\u{00000000e9}/u"],
    ["/[\\u{0000000e9}]/", "/[\\u{0000000000e9}]/"],
    ["/=\\u{0000003}/", "/=\\u{0000000003}/"],
    ["/caf\u00e9/", "/caf\\u{00000e9}/"],
    ["/\\\u00e9/", "/\\u{0000000e9}/"],
    ["/\\\\u{0000003}/", "/\\\\u{0000003}/"],
    ["/\\u{e9}/u", "/\\u{e9}/u"],
]) {
    shouldBe(run(encoded).source, (0, eval)(written).source);
    shouldBe(run(`() => ${encoded}`).toString(), `() => ${written}`);
}

// One frozen object for each place.
{
    const site = run("() => (strings => strings)`\\u{00000e9}`");
    shouldBe([site() === site(), Object.isFrozen(site()), Object.isFrozen(site().raw)], [true, true, true]);
}

// No other text has it, be it the same text, and whichever is compiled first.
for (const order of [[run, $vm.runTaintedString], [$vm.runTaintedString, run]]) {
    const text = `String.raw\`\\u{00000e9}\` // ${order[0] === run}`;
    for (const evaluate of [...order, ...order, $vm.evaluateWithScopeExtension])
        shouldBe(evaluate(text), evaluate === run ? "\u00e9" : "\\u{00000e9}");
}
shouldBe(run("eval('String.raw`\\\\u{00000e9}`')"), "\\u{00000e9}");
shouldBe(run("(0, eval)('String.raw`\\\\u{00000e9}`')"), "\\u{00000e9}");
shouldBe(run("new Function('return String.raw`\\\\u{00000e9}`')()"), "\\u{00000e9}");
shouldBe(String.raw`\u{00000e9}`, "\\u{00000e9}");
shouldBe((() => String.raw`\u{00000e9}`).toString(), "() => String.raw`\\u{00000e9}`");

// An error quotes what was written.
function messageOf(evaluate, text) {
    try {
        evaluate(text);
    } catch (error) {
        return error.message;
    }
}
shouldBe(messageOf(run, "strings`\\u{00000e9}`.a.b"), messageOf(eval, "strings`\u00e9`.a.b"));
shouldBe(messageOf(run, "strings.a`\\u{00000e9}`"), messageOf(eval, "strings.a`\u00e9`"));
