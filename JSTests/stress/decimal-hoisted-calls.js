//@ requireOptions("--useDecimal=1", "--maximumInliningDepth=1")
// A call without effects may be made in front of a loop, and so in front of the checks that guard it.

function construct(isEarly, argument) {
    function inLoop(constructs) {
        let result;
        for (let i = 0; i < 3; ++i) {
            if (constructs)
                result = new Decimal(late);
        }
        return result;
    }
    if (isEarly)
        return inLoop(false);
    let late = argument;
    return inLoop(true);
}
noInline(construct);

const functions = ["round(count).divide(y)", "scale10(count).divide(y)", "round(count).remainder(y)", "scale10(count).mantissa().multiply(y)", "round(count).divide(y).round(1)"].map(source => {
    const f = new Function("y", "count", "computes", `let result = y.isNaN(); for (let i = 0; i < 3; ++i) { if (computes) result = new Decimal("1.25").${source}; } return result;`);
    noInline(f);
    return f;
});

for (let i = 0; i < testLoopCount * 20; ++i) {
    const isIdle = i & 1;
    if (construct(isIdle, i & 2 ? "2.5" : 2.5)?.toString() !== (isIdle ? undefined : "2.5"))
        throw new Error("construct");
    for (const f of functions) {
        if (f(new Decimal(1), isIdle ? "no" : i & 2 ? 1 : 2 ** 40, !isIdle) instanceof Decimal === !!isIdle)
            throw new Error(String(f));
    }
}

// Nor does it throw there, or flatten a long text that nothing asks for.
const [never, neverFlattens] = [0, 1].map(copy => new Function("text", "when", `
    let sum = 0;
    for (let i = 0; i < 20; ++i) {
        if (i === when)
            sum += new Decimal(text).exponent();
    }
    return sum; // ${copy}`));
function behindStore(text, log) {
    for (let i = 0; i < 20; ++i) {
        log.turns = i + 1;
        if (new Decimal(text).isNaN())
            log.turns = 0;
    }
}
[never, neverFlattens, behindStore].forEach(noInline);
for (let i = 0; i < testLoopCount * 2; ++i) {
    never("12.5", 3);
    neverFlattens("12.5", 3);
    behindStore("12.5", { turns: 0 });
}

const rope = "1".repeat(1000) + "2".repeat(1000);
if (neverFlattens(rope, -1) !== 0 || !isRope(rope))
    throw new Error("flattened");

// There is no room for this one.
let longest = "";
for (let bit = 0, piece = "\u3042"; bit < 31; ++bit, piece += bit < 31 ? piece : "")
    longest += piece;
if (never(longest, -1) !== 0)
    throw new Error("never");
for (const f of [log => behindStore(longest, log), log => never(longest, log.turns = 1)]) {
    const log = { turns: 0 };
    let error;
    try {
        f(log);
    } catch (e) {
        error = e;
    }
    if (!(error instanceof RangeError) || log.turns !== 1)
        throw new Error(`${error} in turn ${log.turns}`);
}
