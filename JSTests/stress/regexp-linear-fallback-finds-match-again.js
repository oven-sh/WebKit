//@ requireOptions("--regExpLinearEngineTimeShare=1", "--maxRegExpStackSize=65536", "--regExpStepsOfLastTurn=0")
//@ runDefault
//@ run("no-last-turn", "--useRegExpLastTurn=0")

// RegExp.$1 makes the last match again, from where it was found. Backtracking gives up there at once, and the match needs more steps than a last turn has.
// The first time, the racer has them while backtracking is on its way.

const regExp = new RegExp(`=(?:a${"()".repeat(400)})*!|=(a*)(a*)c\\401\\402$|=(a)|-*-*-*-*-*-*[xy]`);
const front = "-".repeat(2000);
if (!regExp.test(`${front}=${"a".repeat(5000)}c${"a".repeat(5001)}`))
    throw new Error("did not match");
if (RegExp.lastParen !== "a" || RegExp.lastMatch !== "=a" || RegExp.leftContext !== front)
    throw new Error(`matched ${RegExp.lastMatch}`);
