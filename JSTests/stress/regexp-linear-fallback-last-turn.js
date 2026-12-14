//@ requireOptions("--maxRegExpStackSize=65536")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")

// The pattern needs no budget, but backtracking runs out of memory.
const groups = "()".repeat(400);
const match = new RegExp(`^(?:a${groups}){8}b`).exec("aaaaaaaab");
if (match?.[0] !== "aaaaaaaab")
    throw new Error("did not match");

// What test() has found has captures too, though there are too many for backtracking and for an automaton.
if (!new RegExp("(?:(?!(?:a|b)*d)a)*c" + "(x)?".repeat(1600)).test("a".repeat(2000) + "cx") || RegExp.$1 !== "x")
    throw new Error("did not capture");
