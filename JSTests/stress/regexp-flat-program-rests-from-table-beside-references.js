//@ runDefault("--useRegExpJIT=0", "--validateRegExpFlatProgram=1")
//@ runDefault("--useRegExpJIT=0", "--useRegExpImageMode=1")
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault

// A search for a partner that is not there. Each attempt has a group with bounds of its own, so the table of failed searches is asked again and again and never holds an answer. The flat program
// then rests from the table, and goes back to it every so often. A search that began in a rest is not entered, and one that began before it is. Validation compares results and turns with the bytecode.
function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(what + ": " + actual + " instead of " + expected);
}
const show = match => match && match.index + ":" + match[0].length + ":" + match.slice(1).map(group => group === undefined ? "-" : group.length > 20 ? group.length : group).join(",");
const repeat = (count, make) => Array.from({ length: count }, (_, i) => make(i)).join("");

const word = i => "w" + (i * 7919 + 100000).toString(36);
const words = repeat(250, i => word(i) + " ");
const tags = repeat(120, i => "<" + ["div", "p", "li"][i % 3] + " x>item " + i + "</b>");
const stars = "*b".repeat(400);

for (const [source, flags, subject, partner, expected] of [
    ["\\b(\\w+)\\b[\\s\\S]*?\\b\\1\\b", "", words, word(249), "1543:13:w18emv"],
    ["\\b(\\w+)\\b(?=[\\s\\S]*\\b\\1\\b)", "", words, word(249), "1543:6:w18emv"],
    ["<(\\w+)[^>]*>([\\s\\S]*?)<\\/\\1>", "", tags, "</li>", "32:2023:li,2012"],
    ["<(\\w+)[^>]*>([\\s\\S]*?)<\\/\\1>", "i", tags, "</LI>", "32:2023:li,2012"],
    ["(\\*\\*|__|\\*|_)(.+?)\\1(?!\\w)", "", stars, "*", "0:801:*,799"],
    // The JIT counts the turns of these.
    ["\\b(\\w+)\\b(?:\\s+\\w+)*\\s+\\1\\b", "", words, word(249), "1543:13:w18emv"],
    ["<(\\w+) x>(?:[^<]|<(?!\\/\\1>))*<\\/\\1>", "", tags, "</li>", "32:2023:li"],
]) {
    const pattern = new RegExp(source, flags);
    shouldBe(show(pattern.exec(subject)), null, source);
    shouldBe(show(pattern.exec(subject + "\u0101")), null, source + " in 16 bits");
    shouldBe(show(pattern.exec(subject + partner)), expected, source + " with a partner");
    shouldBe(show(pattern.exec(subject + partner + " \u0101")), expected, source + " with a partner in 16 bits");
}

// Attempts at short words send the table to rest. Then comes a long word, where it has the answers.
for (const [source, flags] of [["(\\w)\\w*\\w*\\w*\\1#", ""], ["(\\w)\\w*\\w*\\w*\\1#", "i"], ["(\\w)(?:\\w\\w|\\w)*\\1#", ""]]) {
    const pattern = new RegExp(source, flags);
    const subject = repeat(120, i => "abcd" + i % 10 + " ") + "abcdefghijklmnopqrst" + " ";
    shouldBe(show(pattern.exec(subject + "#")), null, source);
    shouldBe(show(pattern.exec(subject + "xyzx#")), "741:5:x", source + " with a match");
}

// More steps than matchLimit. The JIT does not give such a search up, so the flat program goes on too. One mode is enough: the bytecode takes many times as long.
if (jscOptions().useRegExpImageMode && !jscOptions().useRegExpJIT) {
    const count = 6000;
    const manyWords = repeat(count, i => word(i) + " ");
    shouldBe(show(new RegExp("\\b(\\w+)\\b[\\s\\S]*?\\b\\1\\b").exec(manyWords + word(count - 1))), "41793:13:wscd35", "a long search");
}
