//@ requireOptions("--regExpLinearEngineTimeShare=0.5")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Each reads the rest of the subject from every position and hardly goes back. That takes minutes unless what a run reads is counted.

load("./resources/regexp-time-limit.js", "caller relative");

const subject = "a".repeat(500000) + "\nb!";
for (const regExp of [/(?:a|c)a*b|!/, /(?:a|c)[a-]*b|!/, /(?:a|c).*?b|!/, /(?=a*\n)\w\d|!/, /(?=a*?\n)\w\d|!/, /(?:a|c)a*a[bd]|!/, /(?:aa)*c|!/, /(a)\1*c|!/, /a+(^)b|\b!/]) {
    const match = regExp.exec(subject);
    if (match?.index !== subject.length - 1)
        throw new Error(`${regExp} matched at ${match?.index}`);
}
if (/.*a.*$/.test(subject) || /^.*?a.*$/.test(subject))
    throw new Error("matched a line that is not the last");
if (/(a+)\1b|!/.exec("a".repeat(100000) + "!")?.[0] !== "!")
    throw new Error("did not match");

// A flat program has loops of its own for a run in front of a backreference.
for (const regExp of [/(["']).*?=\1/, /(["']).*=\1/]) {
    const before = $vm.regExpLinearEngineCounts().overBudget;
    if (regExp.test('"x=x'.repeat(500)) || $vm.regExpLinearEngineCounts().overBudget === before)
        throw new Error(`${regExp} matched, or was not over budget`);
}

// In a longer subject the JIT runs out of memory, which ends the search on the bytecode.
const group = /(?:a|c)(?:\w|\s)*?:|!/, short = "a".repeat(30000) + "!";
for (let i = 0; i < 150 && jscOptions().useRegExpJIT; ++i) {
    if (group.exec(short)?.[0] !== "!")
        throw new Error(`${group} did not match`);
}
shouldNotHaveTakenMinutes();
