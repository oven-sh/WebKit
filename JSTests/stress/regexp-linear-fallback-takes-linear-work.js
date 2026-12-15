//@ run("forced", "--forceRegExpLinearEngine=1")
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

// Paths join in front of a group with a choice in it. To remember that by where the group began would soon take all the memory.
for (const [choice, noChoice] of [[/r?("|').*?\1;/, /r?(["']).*?\1;/], [/(?<=;\1.*?("|')r?)/, /(?<=;\1.*?(["'])r?)/]]) {
    const [work, expected] = [choice, noChoice].map(regExp => workOn(regExp, `; ${`"'`.repeat(1000)} ;`, null));
    if (work > 1.5 * expected)
        throw new Error(`${choice}: ${work} steps, and ${expected} for ${noChoice}`);
}
