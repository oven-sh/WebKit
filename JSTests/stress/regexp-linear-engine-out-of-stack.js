//@ runDefault("--forceRegExpLinearEngine=1", "--maxPerThreadStackUsage=67108864", "--maxRegExpStackSize=65536", "--regExpLinearMemoryLimit=0")

// Compiling for the non-backtracking engine takes more stack than compiling for the JIT, so the forced engine can fail to get a pattern
// that it gets at another time.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

// Matches with less and less stack left, for as long as the non-backtracking engine finds the match.
function matchUntilOutOfStack(match, prepare) {
    let result = true;
    function descend(depth) {
        if (!(depth % 100)) {
            prepare?.();
            let before = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
            result = match(depth);
            if (!result || $vm.regExpLinearEngineCounts().answeredByLinearEngine === before)
                return;
        }
        descend(depth + 1);
    }
    let framesFromEnd = 0;
    function findEnd() {
        try {
            findEnd();
        } catch { }
        if (++framesFromEnd === 10000)
            descend(0);
    }
    findEnd();
    shouldBe(result, true);
}

const nested = "(?:xyz".repeat(400) + ")".repeat(400);

// There is no room for a table, so the matches soon begin on backtracking with a larger allowance. test() needs other code than exec().
{
    let regExp = /a*b|a/g;
    matchUntilOutOfStack((depth) => {
        regExp = new RegExp(`a*b|a|${depth}${nested}`, "g");
        return !!regExp.exec("a");
    });
    let subject = "a".repeat(40000);
    regExp.lastIndex = 0;
    for (let i = 0; i < 50; ++i)
        shouldBe(regExp.exec(subject).index, i);
    shouldBe(regExp.test(subject), true);
    shouldBe(regExp.lastIndex, 51);
}

// A match of another RegExp empties the matcher, so each match has to compile the pattern again.
{
    let regExp = new RegExp(`a+|${nested}`);
    matchUntilOutOfStack(() => regExp.test("a"), () => /b+/.test("b"));
}

// With a backreference the engine has a stack of its own, which maxRegExpStackSize bounds.
shouldBe(/(b).*\1/.exec("b" + "a".repeat(10000) + "b")?.[0].length, 10002);
