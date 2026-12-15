//@ requireOptions("--maxRegExpStackSize=65536", "--regExpLinearEngineTimeShare=0")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")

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

// If the linear engine declines the pattern, the match is given up.
const declined = new RegExp(`^(?:a${groups})*${"(?=".repeat(9)}b${")".repeat(9)}`);
if (declined.exec("a".repeat(5000) + "b") || $vm.regExpLinearEngineCounts().givenUp !== 1)
    throw new Error("was not counted as given up");

// So is one for which it would take far longer than backtracking has.
const before = $vm.regExpLinearEngineCounts().stepsOfLinearEngine;
const hard = new RegExp(`^(?:a${groups})*!|-(b*)(b*)(b*)c\\401\\402\\403$`);
if (hard.exec(`${"a".repeat(5000)}-${"b".repeat(300)}c${"b".repeat(301)}`) || $vm.regExpLinearEngineCounts().givenUp !== 2 || $vm.regExpLinearEngineCounts().stepsOfLinearEngine - before > 3e6)
    throw new Error("was not given up in time");
