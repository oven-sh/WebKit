//@ runDefault("--forceRegExpLinearEngine=1", "--maxPerThreadStackUsage=67108864", "--maxRegExpStackSize=65536")

// Compiling for the non-backtracking engine takes more stack than compiling for the JIT, so the forced engine can fail to get a pattern
// that it gets at another time.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

// Matches with less and less stack left, for as long as the non-backtracking engine finds the match.
function matchUntilOutOfStack(match) {
    let result = true;
    function descend(depth) {
        if (!(depth % 100)) {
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
