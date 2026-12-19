//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// Each of these tries tens of thousands of turns from each place, and every match holds a text that stands at a few places or nowhere. A long search looks for that text, and goes on where a match can begin.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const run = "ab c".repeat(250000);
const wide = "あ";

for (const [regExp, subject] of [
    [/(?:[^"\\]|\\.){1,65535}"/, run],
    [/(?:[^"\\]|\\.){1,65535}"/, '"' + run],
    [/(?:[^"\\]|\\.){1,65535}"/, '"' + run + wide],
    [/"(?:[^"\\]|\\.){1,65535}"/, run + '"' + run],
    [/((?:[^"\\]|\\.){1,65535})"/, '"' + run],
    [/(?:[^"\\]|\\.){1,65535}"/u, '"' + run],
    [/a(?:[ab ]|c){0,60000}!/, run],
    [/(?:ab| c){1,30000}!/, "!" + run],
]) {
    shouldBe(regExp.exec(subject), null, `${regExp}`);
    shouldBe(regExp.test(subject), false, `test() with ${regExp}`);
    shouldBe(subject.search(regExp), -1, `search() with ${regExp}`);
}

// The text stands farther behind, and matches begin as far in front of it as the count allows.
for (const [regExp, subject, index, length] of [
    [/(?:[^"\\]|\\.){0,1000}"/, run + '"', run.length - 1000, 1001],
    [/(?:[^"\\]|\\.){0,1000}"/, run + '"' + run, run.length - 1000, 1001],
    [/(?:[^"\\]|\\.){0,1000}"/, run + wide + '"', run.length + 1 - 1000, 1001],
    [/(?:[^"\\]|\\.){0,1000}"/u, run + "\u{1f600}" + '"', run.length - 999, 1002],
    [/(?:[^"\\]|\\.){1,1000}"/, '"' + run + '"', run.length + 1 - 1000, 1001],
    [/(?:ab| c){1,500}!/, run + "!", run.length - 1000, 1001],
    [/(?:ab| c){2,500}!|(?:ab| c){1,700}\?/, run + "!" + run + "?", run.length - 1000, 1001],
    [/(?:ab| c){1,500}(?:!|\?)/, run + "?" + run + "!", run.length - 1000, 1001],
    [/^zz|(?:ab| c){1,500}!/, run + "!", run.length - 1000, 1001],
]) {
    const match = regExp.exec(subject);
    shouldBe(match?.index, index, `index of ${regExp}`);
    shouldBe(match[0].length, length, `length of ${regExp}`);
}

// A match begins where its line does.
{
    const line = "ab c".repeat(10000);
    const match = /.*(?:ab| c){1,500}!.*/.exec(line + "\n" + line + "!" + line);
    shouldBe(match?.index, line.length + 1, "index of a line");
    shouldBe(match[0].length, 2 * line.length + 1, "length of a line");
}

// An alternative that matches the end of the subject holds no text.
shouldBe(/(?:[^"\\]|\\.){1,65535}"|$/.exec('"' + "ab c".repeat(5000))?.index, 20001, "the end of the subject");

// lastIndex.
{
    const regExp = /(?:ab| c){1,500}!/g;
    const subject = run + "!" + run + "!" + run;
    shouldBe(subject.match(regExp).length, 2, "number of matches");
    regExp.lastIndex = run.length + 1;
    shouldBe(regExp.exec(subject)?.index, 2 * run.length + 1 - 1000, "index behind lastIndex");
}
