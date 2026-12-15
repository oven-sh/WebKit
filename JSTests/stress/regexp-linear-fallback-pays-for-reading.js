//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")

// Backtracking drops the first alternative, but an automaton follows it to the end of the subject.
// Each match is a little over budget, so this takes minutes if the automaton reads for free.

load("./resources/regexp-time-limit.js", "caller relative");

// With fewer letters backtracking finds each match again before the linear engine gets a turn. The bytecode pays more for them.
const word = "x" + "a".repeat(jscOptions().useRegExpJIT ? 11 : 8);
const count = 5000;
const subject = "-" + word.repeat(count) + " ".repeat(16000000);
const regExp = /x(?:[^]{2})*(^)y|x(?:a+)+b|x/g;
let steps = 0;
for (let i = 0; i < count; ++i) {
    steps -= $vm.regExpLinearEngineCounts().stepsOfLinearEngine;
    if (!regExp.test(subject) || regExp.lastIndex !== word.length * i + 2)
        throw new Error(`match ${i} ends at ${regExp.lastIndex}`);
    steps += $vm.regExpLinearEngineCounts().stepsOfLinearEngine;
    // A short subject in between must not make it any cheaper.
    ("-" + word).search(regExp);
}
if (!steps)
    throw new Error("the linear engine had no turn");
shouldNotHaveTakenMinutes();
