//@ requireOptions("--useDollarVM=true")

// The six URI functions, for 8-bit and 16-bit strings, against the results of V8 (node 26), and
// which string cell encodeURI, encodeURIComponent and escape return. Where they change no code
// unit they return the argument, if that is an 8-bit string that is not a part of another string.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(message + ": expected " + JSON.stringify(expected) + " but got " + JSON.stringify(actual));
}

function shouldThrow(func, errorType, message) {
    let error;
    try {
        func();
    } catch (e) {
        error = e;
    }
    if (!error)
        throw new Error(message + ": did not throw");
    if (!(error instanceof errorType))
        throw new Error(message + ": expected " + errorType.name + " but got " + error);
}

function sixteenBit(string) {
    return $vm.make16BitStringIfPossible(string);
}

function is8Bit(string) {
    return $vm.value(string).includes("8Bit:(1)");
}

const expectations = {
    encodeURIComponent: [
        ["", ""],
        ["a", "a"],
        ["photos", "photos"],
        ["my-bucket-2026-10-16-cat.jpg", "my-bucket-2026-10-16-cat.jpg"],
        ["my file (1) \u00e9+copy&x=1.jpg", "my%20file%20(1)%20%C3%A9%2Bcopy%26x%3D1.jpg"],
        ["!'()*-._~", "!'()*-._~"],
        ["!#$&'()*+,-./:;=?@_~", "!%23%24%26'()*%2B%2C-.%2F%3A%3B%3D%3F%40_~"],
        ["%", "%25"],
        ["100%", "100%25"],
        ["%41", "%2541"],
        ["%zz", "%25zz"],
        ["%u0041", "%25u0041"],
        ["%u00e9", "%25u00e9"],
        ["%E2%82%AC", "%25E2%2582%25AC"],
        ["%F0%9F%98%80", "%25F0%259F%2598%2580"],
        ["\u00ff", "%C3%BF"],
        ["\u00e9t\u00e9", "%C3%A9t%C3%A9"],
        ["\u20ac", "%E2%82%AC"],
        ["\ud83d\ude00", "%F0%9F%98%80"],
        ["a\ud83d\ude00b", "a%F0%9F%98%80b"],
        ["\u0100", "%C4%80"],
        ["@*+-./_", "%40*%2B-.%2F_"],
        ["<>", "%3C%3E"],
        ["\ud800x", URIError],
        ["\udc00", URIError],
        ["x\ud83d", URIError],
    ],
    encodeURI: [
        ["", ""],
        ["a", "a"],
        ["photos", "photos"],
        ["my-bucket-2026-10-16-cat.jpg", "my-bucket-2026-10-16-cat.jpg"],
        ["my file (1) \u00e9+copy&x=1.jpg", "my%20file%20(1)%20%C3%A9+copy&x=1.jpg"],
        ["!'()*-._~", "!'()*-._~"],
        ["!#$&'()*+,-./:;=?@_~", "!#$&'()*+,-./:;=?@_~"],
        ["%", "%25"],
        ["100%", "100%25"],
        ["%41", "%2541"],
        ["%zz", "%25zz"],
        ["%u0041", "%25u0041"],
        ["%u00e9", "%25u00e9"],
        ["%E2%82%AC", "%25E2%2582%25AC"],
        ["%F0%9F%98%80", "%25F0%259F%2598%2580"],
        ["\u00ff", "%C3%BF"],
        ["\u00e9t\u00e9", "%C3%A9t%C3%A9"],
        ["\u20ac", "%E2%82%AC"],
        ["\ud83d\ude00", "%F0%9F%98%80"],
        ["a\ud83d\ude00b", "a%F0%9F%98%80b"],
        ["\u0100", "%C4%80"],
        ["@*+-./_", "@*+-./_"],
        ["<>", "%3C%3E"],
        ["\ud800x", URIError],
        ["\udc00", URIError],
        ["x\ud83d", URIError],
    ],
    escape: [
        ["", ""],
        ["a", "a"],
        ["photos", "photos"],
        ["my-bucket-2026-10-16-cat.jpg", "my-bucket-2026-10-16-cat.jpg"],
        ["my file (1) \u00e9+copy&x=1.jpg", "my%20file%20%281%29%20%E9+copy%26x%3D1.jpg"],
        ["!'()*-._~", "%21%27%28%29*-._%7E"],
        ["!#$&'()*+,-./:;=?@_~", "%21%23%24%26%27%28%29*+%2C-./%3A%3B%3D%3F@_%7E"],
        ["%", "%25"],
        ["100%", "100%25"],
        ["%41", "%2541"],
        ["%zz", "%25zz"],
        ["%u0041", "%25u0041"],
        ["%u00e9", "%25u00e9"],
        ["%E2%82%AC", "%25E2%2582%25AC"],
        ["%F0%9F%98%80", "%25F0%259F%2598%2580"],
        ["\u00ff", "%FF"],
        ["\u00e9t\u00e9", "%E9t%E9"],
        ["\u20ac", "%u20AC"],
        ["\ud83d\ude00", "%uD83D%uDE00"],
        ["a\ud83d\ude00b", "a%uD83D%uDE00b"],
        ["\u0100", "%u0100"],
        ["@*+-./_", "@*+-./_"],
        ["<>", "%3C%3E"],
        ["\ud800x", "%uD800x"],
        ["\udc00", "%uDC00"],
        ["x\ud83d", "x%uD83D"],
    ],
    decodeURIComponent: [
        ["", ""],
        ["a", "a"],
        ["photos", "photos"],
        ["my-bucket-2026-10-16-cat.jpg", "my-bucket-2026-10-16-cat.jpg"],
        ["my file (1) \u00e9+copy&x=1.jpg", "my file (1) \u00e9+copy&x=1.jpg"],
        ["!'()*-._~", "!'()*-._~"],
        ["!#$&'()*+,-./:;=?@_~", "!#$&'()*+,-./:;=?@_~"],
        ["%", URIError],
        ["100%", URIError],
        ["%41", "A"],
        ["%zz", URIError],
        ["%u0041", URIError],
        ["%u00e9", URIError],
        ["%E2%82%AC", "\u20ac"],
        ["%F0%9F%98%80", "\ud83d\ude00"],
        ["\u00ff", "\u00ff"],
        ["\u00e9t\u00e9", "\u00e9t\u00e9"],
        ["\u20ac", "\u20ac"],
        ["\ud83d\ude00", "\ud83d\ude00"],
        ["a\ud83d\ude00b", "a\ud83d\ude00b"],
        ["\u0100", "\u0100"],
        ["@*+-./_", "@*+-./_"],
        ["<>", "<>"],
        ["\ud800x", "\ud800x"],
        ["\udc00", "\udc00"],
        ["x\ud83d", "x\ud83d"],
    ],
    decodeURI: [
        ["", ""],
        ["a", "a"],
        ["photos", "photos"],
        ["my-bucket-2026-10-16-cat.jpg", "my-bucket-2026-10-16-cat.jpg"],
        ["my file (1) \u00e9+copy&x=1.jpg", "my file (1) \u00e9+copy&x=1.jpg"],
        ["!'()*-._~", "!'()*-._~"],
        ["!#$&'()*+,-./:;=?@_~", "!#$&'()*+,-./:;=?@_~"],
        ["%", URIError],
        ["100%", URIError],
        ["%41", "A"],
        ["%zz", URIError],
        ["%u0041", URIError],
        ["%u00e9", URIError],
        ["%E2%82%AC", "\u20ac"],
        ["%F0%9F%98%80", "\ud83d\ude00"],
        ["\u00ff", "\u00ff"],
        ["\u00e9t\u00e9", "\u00e9t\u00e9"],
        ["\u20ac", "\u20ac"],
        ["\ud83d\ude00", "\ud83d\ude00"],
        ["a\ud83d\ude00b", "a\ud83d\ude00b"],
        ["\u0100", "\u0100"],
        ["@*+-./_", "@*+-./_"],
        ["<>", "<>"],
        ["\ud800x", "\ud800x"],
        ["\udc00", "\udc00"],
        ["x\ud83d", "x\ud83d"],
    ],
    unescape: [
        ["", ""],
        ["a", "a"],
        ["photos", "photos"],
        ["my-bucket-2026-10-16-cat.jpg", "my-bucket-2026-10-16-cat.jpg"],
        ["my file (1) \u00e9+copy&x=1.jpg", "my file (1) \u00e9+copy&x=1.jpg"],
        ["!'()*-._~", "!'()*-._~"],
        ["!#$&'()*+,-./:;=?@_~", "!#$&'()*+,-./:;=?@_~"],
        ["%", "%"],
        ["100%", "100%"],
        ["%41", "A"],
        ["%zz", "%zz"],
        ["%u0041", "A"],
        ["%u00e9", "\u00e9"],
        ["%E2%82%AC", "\u00e2\u0082\u00ac"],
        ["%F0%9F%98%80", "\u00f0\u009f\u0098\u0080"],
        ["\u00ff", "\u00ff"],
        ["\u00e9t\u00e9", "\u00e9t\u00e9"],
        ["\u20ac", "\u20ac"],
        ["\ud83d\ude00", "\ud83d\ude00"],
        ["a\ud83d\ude00b", "a\ud83d\ude00b"],
        ["\u0100", "\u0100"],
        ["@*+-./_", "@*+-./_"],
        ["<>", "<>"],
        ["\ud800x", "\ud800x"],
        ["\udc00", "\udc00"],
        ["x\ud83d", "x\ud83d"],
    ],
};

const functions = { encodeURIComponent, encodeURI, escape, decodeURIComponent, decodeURI, unescape };

for (const [name, rows] of Object.entries(expectations)) {
    const func = functions[name];
    for (const [input, expected] of rows) {
        for (const [kind, string] of [["8-bit", input], ["16-bit", sixteenBit(input)]]) {
            shouldBe(string, input, name + " " + kind + " input");
            const message = name + "(" + JSON.stringify(input) + ") " + kind;
            if (typeof expected === "string") {
                const result = func(string);
                shouldBe(result, expected, message);
                shouldBe(result.length, expected.length, message + " length");
                // A result is 8-bit when it can be: a 16-bit argument that is returned as is is
                // narrowed, and an escaped result is ASCII.
                if (result.length && [...result].every(c => c.charCodeAt(0) < 0x100))
                    shouldBe(is8Bit(result), true, message + " is 8-bit");
            } else
                shouldThrow(() => func(string), expected, message);
        }
    }
}

// The argument is read as a string once, before anything else.
for (const [name, func] of Object.entries(functions)) {
    let calls = 0;
    const object = { toString() { calls++; return "a b"; } };
    func(object);
    shouldBe(calls, 1, name + " toString calls");
    shouldThrow(() => func(Symbol()), TypeError, name + "(Symbol())");
    shouldThrow(() => func({ toString() { throw new RangeError("x"); } }), RangeError, name + " toString throws");
    shouldBe(func(12345), "12345", name + "(12345)");
    shouldBe(func(true), "true", name + "(true)");
    shouldBe(func({ toString() { return "plain-text"; } }), "plain-text", name + " of an object");
}
shouldBe(encodeURIComponent(1e21), "1e%2B21", "encodeURIComponent(1e21)");
shouldBe(encodeURIComponent(), "undefined", "encodeURIComponent()");
shouldBe(escape(null), "null", "escape(null)");
shouldBe(unescape(undefined), "undefined", "unescape(undefined)");

// Which cell is returned.
function sameCell(a, b) {
    return addressOf(a) === addressOf(b);
}

const plain = "my-bucket-2026-10-16-cat.jpg";
const text = createNonRopeNonAtomString("0123456789/" + plain + "/0123456789");

for (const [name, func] of Object.entries({ encodeURIComponent, encodeURI, escape })) {
    // A string of its own, and a rope, which the function resolves in its place.
    const flat = createNonRopeNonAtomString(plain);
    shouldBe(sameCell(func(flat), flat), true, name + " returns a flat 8-bit argument");
    const rope = createNonRopeNonAtomString("my-bucket-2026") + createNonRopeNonAtomString("-10-16-cat.jpg");
    shouldBe(isRope(rope), true, name + " rope");
    shouldBe(sameCell(func(rope), rope), true, name + " returns a rope argument");
    shouldBe(isRope(rope), false, name + " resolved its argument");
    shouldBe(sameCell(func("x"), "x"), true, name + " returns a single character");
    shouldBe(sameCell(func(""), ""), true, name + " returns the empty string");

    // A part of another string keeps that string alive. The result is a string of its own.
    const resolved = text.slice(11, 11 + plain.length);
    shouldBe(isRope(resolved), true, "a slice is a rope");
    shouldBe(/\s/.test(resolved), false, "a slice without a space");
    shouldBe(isRope(resolved), false, "a search resolves a slice");
    const parts = {
        "slice": text.slice(11, 11 + plain.length),
        "resolved slice": resolved,
        "substring": text.substring(11, 11 + plain.length),
        "substr": text.substr(11, plain.length),
        "split": text.split("/")[1],
        "match": /[a-z][^/]*/.exec(text)[0],
        "trim": createNonRopeNonAtomString("  " + plain + "  ").trim(),
    };
    for (const [how, part] of Object.entries(parts)) {
        const result = func(part);
        shouldBe(sameCell(result, part), false, name + " copies a " + how + " result");
        shouldBe(isRope(result), false, name + " of a " + how + " result is not a rope");
        shouldBe(is8Bit(result), true, name + " of a " + how + " result is 8-bit");
        shouldBe(result, plain, name + " of a " + how + " result");
        shouldBe(part, plain, how);
    }

    // A 16-bit argument: an 8-bit copy where the code units fit, as before.
    const wide = sixteenBit(plain);
    shouldBe(is8Bit(wide), false, name + " 16-bit input");
    const narrowed = func(wide);
    shouldBe(narrowed, plain, name + " of a 16-bit string");
    shouldBe(is8Bit(narrowed), true, name + " narrows a 16-bit string");
    shouldBe(func(sixteenBit("x")), "x", name + " of a 16-bit single character");
}

// A changed result is never the argument.
for (const [name, func, input] of [
    [ "encodeURIComponent", encodeURIComponent, "a b" ], [ "encodeURI", encodeURI, "a b" ], [ "escape", escape, "a b" ],
    [ "decodeURIComponent", decodeURIComponent, "a%20b" ], [ "decodeURI", decodeURI, "a%20b" ], [ "unescape", unescape, "a%20b" ],
]) {
    const flat = createNonRopeNonAtomString(input);
    const result = func(flat);
    shouldBe(sameCell(result, flat), false, name + " of a changed string");
    shouldBe(flat, input, name + " leaves its argument");
}

// An escape that the function keeps: the result has the argument's code units, and is built.
shouldBe(decodeURI("a%2Fb%3F"), "a%2Fb%3F", "decodeURI keeps reserved escapes");
shouldBe(unescape("100%"), "100%", "unescape keeps a lone percent sign");
shouldBe(unescape("%zz%u12"), "%zz%u12", "unescape keeps what is no escape");

// A large result.
{
    const input = "\u00e9".repeat(100000);
    shouldBe(encodeURIComponent(input), "%C3%A9".repeat(100000), "encodeURIComponent of 100000 escapes");
    shouldBe(encodeURI("a".repeat(1000) + input), "a".repeat(1000) + "%C3%A9".repeat(100000), "encodeURI of a prefix and 100000 escapes");
    shouldBe(escape(input), "%E9".repeat(100000), "escape of 100000 escapes");
    shouldBe(escape(sixteenBit("\u20ac".repeat(1000))), "%u20AC".repeat(1000), "escape of 1000 %u escapes");
    shouldBe(encodeURIComponent("\u20ac\ud83d\ude00\u07ff ".repeat(1000)), "%E2%82%AC%F0%9F%98%80%DF%BF%20".repeat(1000), "encodeURIComponent of 16-bit text");
    shouldBe(decodeURIComponent("%C3%A9".repeat(100000)), input, "decodeURIComponent of 100000 escapes");
    shouldBe(decodeURIComponent("a".repeat(1000) + "%C3%A9".repeat(100000)), "a".repeat(1000) + input, "decodeURIComponent of a prefix and 100000 escapes");
    shouldBe(unescape("%E9".repeat(100000)), input, "unescape of 100000 escapes");
    shouldBe(unescape("a".repeat(1000) + "%u00E9".repeat(100000)), "a".repeat(1000) + input, "unescape of a prefix and 100000 escapes");
}

// The checks of the surrogates come before the result is made.
shouldThrow(() => encodeURIComponent("a b".repeat(1000) + "\ud800"), URIError, "a lone surrogate behind escapes");
shouldThrow(() => encodeURI("\ud83d\ude00".repeat(1000) + "\ude00"), URIError, "a lone trail surrogate behind pairs");
