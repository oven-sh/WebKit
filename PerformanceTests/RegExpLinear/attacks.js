// One cold match of hostile input: jsc <options> attacks.js -- <name> <length>. Without arguments it lists the names.
// Prints milliseconds and whether the answer is right.

let seed = 1;
const coinFlips = n => Array.from({ length: n }, () => (seed = Math.imul(seed, 1103515245) + 12345 >>> 0) >>> 31 ? "a" : "b").join("");

// The pattern, the subject, and how many matches it has. Compiled programs reject a subject that lacks a text
// that every match holds, so the subjects end with that text.
const attacks = {
    "nested": [/^(a+)+$/, n => "a".repeat(n) + "!", 0],
    "nested-then-match": [/^(?:(a+)+b|a*!)/, n => "a".repeat(n) + "!", 1],
    "empty-iterations": [/(a*)*b/, n => "a".repeat(n) + "!b", 1],
    "words": [/^(\w+\s?)*$/, n => "word ".repeat(n / 5) + "!", 0],
    "optionals": [new RegExp("a?".repeat(40) + "a{40}b"), n => "a".repeat(n) + "!b", 0],
    "counted": [/(.*){1,32000}[bc]\b/, n => "a".repeat(n) + "ba", 0],
    "trailing-spaces": [/\s+$/, n => " ".repeat(n) + "!", 0],
    "trim": [/^\s+|\s+$/, n => "!" + " ".repeat(n) + "!", 0],
    "link": [/\[([^\]]*)\]\(([^)]*)\)x/, n => "[](".repeat(n / 3) + "))x", 0],
    "dot-stars": [/.*.*=.*;/, n => ";" + "=".repeat(n) + "\n;", 0],
    "lazy": [/<!--[\s\S]*?-->/, n => "<!--".repeat(n / 4), 0],
    "last-line": [/.*a.*$/, n => "a".repeat(n) + "\n", 0],
    "lookahead": [/(?=.*?x)(?=.*y)/, n => "a".repeat(n) + "x", 0],
    "lookbehind": [/(?<=x(a+)+)a/, n => "a".repeat(n), 0],
    "unicode": [/^(\p{L}+\s?)+$/u, n => "あ\u{20bb7}".repeat(n / 3) + "!", 0],
    "many-small-matches": [/(a+)+b|!/g, n => ("a".repeat(19) + "!").repeat(n / 20), n => n / 20],
    "state-explosion": [/(?:a|b|ab)*a[ab]{20}c/, n => coinFlips(n) + "b".repeat(21) + "c", 0],
    "state-explosion-mild": [/a[ab]{20}[ab]{0,90}\b[ab]/, coinFlips, 0],
    "huge-nfa": [/(?:a+){5000}b\b/, n => "a".repeat(n) + "ba", 0],
    "backreference": [/(a+)\1b\b/, n => "a".repeat(n) + "ba", 0],
    "all-matches": [/a*b|a/g, n => "a".repeat(n), n => n],
    "unprotected/distinct-references": [/<(\w+)>.*?<\/\1>/, n => Array.from({ length: n / 8 }, (_, i) => `<a${i}>`).join("") + "</b>", 0],
};

if (!globalThis.arguments?.length)
    print(Object.keys(attacks).join("\n"));
else {
    const [regExp, makeSubject, expected] = attacks[arguments[0]];
    const length = +arguments[1];
    const subject = makeSubject(length);
    /\0./.test(subject); // Resolves the rope.
    const start = preciseTime();
    const result = subject.match(regExp);
    const time = preciseTime() - start;
    const count = !result ? 0 : regExp.global ? result.length : 1;
    print((time * 1e3).toFixed(3), count === (typeof expected === "function" ? expected(length) : expected) ? "right" : "WRONG");
}
