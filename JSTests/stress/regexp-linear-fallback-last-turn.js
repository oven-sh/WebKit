//@ requireOptions("--maxRegExpStackSize=65536")
//@ runDefault
//@ run("few-steps", "--regExpStepsOfLastTurn=1000000")
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")

// The match takes few steps, but backtracking runs out of memory.
const groups = "()".repeat(400);
const match = new RegExp(`^(?:a${groups}){8}b`).exec("aaaaaaaab");
if (match?.[0] !== "aaaaaaaab")
    throw new Error("did not match");

// The last turn compiles the pattern, however long its source is, and however often it repeats.
if (!new RegExp(`^(?:a${groups}){8}[${"\\u0062".repeat(400000)}]`).exec("aaaaaaaab"))
    throw new Error("did not compile");
if (!new RegExp(`^(?:a${groups}){8}b{1,100000}`).exec("aaaaaaaab".padEnd(100000)))
    throw new Error("did not compile a repetition");

// It has steps for each character.
if (!new RegExp(`^(?:a${groups}){8}b*!`).test("aaaaaaaa" + "b".repeat(3000000) + "!"))
    throw new Error("did not read a long subject");

// What test() has found has captures too, though there are too many for backtracking and for an automaton.
if (!new RegExp("(?:(?!(?:a|b)*d)a)*c" + "(x)?".repeat(1600) + "!").test("a".repeat(2000) + "cx!") || RegExp.$1 !== "x")
    throw new Error("did not capture");
if (!new RegExp(`^(?:a${groups})*b`).exec("a".repeat(5000) + "b"))
    throw new Error("did not have the steps to capture");
if (!new RegExp(`^(?:(a)|${groups}x)*b{0,500000}!`).exec(`${"a".repeat(100000)}!`.padEnd(300000)))
    throw new Error("did not have the steps or the stack to capture with a count that is not unrolled");

// The linear engine has no room for this table. Backtracking still gets to the end.
const answered = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
if (new RegExp(`(?:a|c)a*b\\b|(!)\\1|${"xy".repeat(1000)}`).exec(`${"a".repeat(20000)}bb!!`.padEnd(100000))?.[0] !== "!!" || $vm.regExpLinearEngineCounts().answeredByLinearEngine !== answered)
    throw new Error("was not left to backtracking");

// If the linear engine runs out of memory too, the match is given up.
const declined = new RegExp(`^(?:a${groups})*\\1b`);
if (declined.exec("a".repeat(5000) + "b") || $vm.regExpLinearEngineCounts().givenUp !== 1)
    throw new Error("was not counted as given up");

// So is one for which it needs more steps than it may take.
const before = $vm.regExpLinearEngineCounts().stepsOfLinearEngine;
const hard = new RegExp(`^(?:a${groups})*!|-(b*)(b*)(b*)c\\401\\402\\403$`);
if (hard.exec(`${"a".repeat(5000)}-${"b".repeat(2000)}c${"b".repeat(2001)}`) || $vm.regExpLinearEngineCounts().givenUp !== 2 || $vm.regExpLinearEngineCounts().stepsOfLinearEngine - before > jscOptions().regExpStepsOfLastTurn + 2e6)
    throw new Error("was not given up in time");

// Captures may take more, but not any number: each iteration clears all these groups.
if (jscOptions().regExpStepsOfLastTurn <= 1000000) {
    if (new RegExp(`^(?:a|${"(b)".repeat(10000)})*!`).exec("a".repeat(50000) + "!") || $vm.regExpLinearEngineCounts().givenUp !== 3)
        throw new Error("was not given up for its captures");
}
