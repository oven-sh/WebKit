//@ run("forced", "--forceRegExpLinearEngine=1")
//@ run("counters", "--forceRegExpLinearEngine=1", "--regExpLinearUnrollingLimit=0")
//@ run("single-steps", "--forceRegExpLinearEngine=1", "--regExpStepsPerSliceForTesting=1")
//@ run("table", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0")

// Counts the work of the linear engine instead of its time, so a small subject is enough to notice work that is quadratic.

function workOn(regExp, subject, expected) {
    const before = $vm.regExpLinearEngineCounts().stepsOfLinearEngine;
    const matches = subject.match(regExp);
    const work = $vm.regExpLinearEngineCounts().stepsOfLinearEngine - before;
    if (JSON.stringify(matches) !== JSON.stringify(expected))
        throw new Error(`${regExp}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(matches)}`);
    if (!work)
        throw new Error(`${regExp}: no work was counted`);
    return work;
}

function check(regExp, subjectOf, expectedOf = () => null) {
    const [short, long] = [1000, 4000].map(n => workOn(regExp, subjectOf(n), expectedOf(n)));
    if (long > 6 * short)
        throw new Error(`${regExp}: ${short} steps for a subject, and ${long} for one that is four times as long`);
}

const a = n => "a".repeat(n);
check(/(a+)+b/, a);
check(/a*a*a*b/, a);
check(/a(?=.*b)/g, a);
check(/a*b|a/g, a, n => Array(n).fill("a"));

// The texts of the quotes are few. What the lookahead captures is different at each position, but nothing asks for it before the end.
check(/(["'])(?:(?=(.*))a)*?\1/, n => '"' + a(n));
check(/(["'])(?:(?=(.*))a)*?\1$/, n => `"${a(n)}"`, n => [`"${a(n)}"`, '"', 'a"']);
check(/(["'])(?:(?=(?=(a*))(a*))a)*?\1$/, n => `"${a(n)}"`, n => [`"${a(n)}"`, '"', "a", "a"]);
// Here something does, so each position has a text of its own. The lookahead does not read it again.
check(/(["'])(?:(?=(.*))a)*?\1\2/, n => '"' + a(n));
// Behind its last reference a text makes no difference.
check(/^(?:\b(\w+)(?: \1\b)* ?)*!/, n => Array.from({ length: n / 4 }, (_, i) => "w" + (i >> 1) % 97).join(" "));

// Each of a few texts takes a pass over the subject.
check(/<(t[dh])>.*?<\/\1>/i, n => "<td><th>".repeat(n / 8) + "</tt>");
check(/<(?=(h[1-6])>)(.*?)<\/\1>/i, n => "<h1><h2><h3><h4>".repeat(n / 16) + "</h5>");
check(/<([1-4]{2}|hr)>.*?<\/\1>/i, n => "<11><12><13><14><21><22><23><24><31><32><hr>".repeat(n / 44) + "</44>");
// The ways to spell a word are one text.
const spell = (word, bits) => Array.from(word, (letter, i) => bits >> i & 1 ? letter.toUpperCase() : letter).join("");
check(/<(subheading\d)>.*?<\/\1>/i, n => Array.from({ length: n / 13 }, (_, i) => `<${spell("subheading", i)}${i % 3}>`).join("") + "</subheading9>");

// A long text is compared only where the rest can follow it.
check(/^(\w+) .*\1!/, n => `${a(n / 4)} ${a(n)}x!`);
check(/$(?<=!\1.* (\w+))/, n => `!x${a(n)} ${a(n / 4)}`);

// The texts are many, but none has the last character.
check(/^(a+)+\1$/, n => a(n) + "!");

// Paths join in front of a group with a choice in it. To remember that by where the group began would soon take all the memory.
for (const [choice, noChoice] of [[/r?("|').*?\1;/, /r?(["']).*?\1;/], [/(?<=;\1.*?("|')r?)/, /(?<=;\1.*?(["'])r?)/]]) {
    const [work, expected] = [choice, noChoice].map(regExp => workOn(regExp, `; ${`"'`.repeat(1000)} ;`, null));
    if (work > 1.5 * expected)
        throw new Error(`${choice}: ${work} steps, and ${expected} for ${noChoice}`);
}
