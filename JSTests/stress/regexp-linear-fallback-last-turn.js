//@ requireOptions("--maxRegExpStackSize=65536")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")

// The pattern needs no budget, but backtracking runs out of memory.
const groups = "()".repeat(400);
const match = new RegExp(`^(?:a${groups}){8}b`).exec("aaaaaaaab");
if (match?.[0] !== "aaaaaaaab")
    throw new Error("did not match");

// The last turns can pay for compiling, however long the source is.
if (!new RegExp(`^(?:a${groups}){8}[${"\\u0062".repeat(400000)}]`).exec("aaaaaaaab"))
    throw new Error("did not compile");

// What test() has found has captures too, though there are too many for backtracking and for an automaton.
if (!new RegExp("(?:(?!(?:a|b)*d)a)*c" + "(x)?".repeat(1600)).test("a".repeat(2000) + "cx") || RegExp.$1 !== "x")
    throw new Error("did not capture");

// If the linear engine declines the pattern, the match is given up. It is the only one here.
const declined = new RegExp(`^(?:a${groups})*${"(?=".repeat(9)}b${")".repeat(9)}`);
if (declined.exec("a".repeat(5000) + "b") || $vm.regExpLinearEngineCounts().givenUp !== 1)
    throw new Error("was not counted as given up");
