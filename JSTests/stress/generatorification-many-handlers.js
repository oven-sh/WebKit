//@ runDefault
// The handlers of nested try blocks are found in time that does not grow with their number times the length of the function.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error("bad value: " + actual + ", expected " + expected);
}

const many = "(a" + (",a" + "*a".repeat(49)).repeat(300) + ")";
const nested = "let v = []; await 0;" + "try{".repeat(1500) + "while (f && f.call(f.call(f.call(" + many + "))));" + "}catch{}".repeat(1500) + "return v";
const start = preciseTime();
let a = 1;
shouldBe(typeof new Function("a", "return async function(f){" + nested + "}")(1)(), "object");
const seconds = preciseTime() - start;
// It takes about a fifth of a second, and took 9 to 17 seconds.
if (seconds > 5)
    throw new Error("took " + seconds + " s");

// The innermost handler is the one that counts, at each end of each block.
const log = [];
async function inner() {
    let kept = { name: "kept" };
    try {
        try {
            await 0;
            throw 1;
        } catch (e) {
            log.push("a" + e + kept.name);
            await 0;
            throw e + 1;
        } finally {
            log.push("b" + kept.name);
            await 0;
        }
    } catch (e) {
        log.push("c" + e + kept.name);
    }
    try {
        await 0;
    } catch {
        log.push("no");
    }
    try {
        await 0;
        null.x;
    } catch (e) {
        log.push("d" + kept.name);
    }
    return kept.name;
}
let result;
inner().then(value => { result = value; });
drainMicrotasks();
shouldBe(result, "kept");
shouldBe(log.join(), "a1kept,bkept,c2kept,dkept");
