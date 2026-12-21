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

// One that has begun on backtracking stays there, though test() needs other code than exec(). There is no room for a table.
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

// That also bounds what it must remember for one attempt. What earlier attempts and subjects have needed does not count.
{
    function isAnswered(regExp, subject) {
        let before = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
        shouldBe(regExp.exec(subject)?.[1], "z");
        return $vm.regExpLinearEngineCounts().answeredByLinearEngine > before;
    }
    let subject = "xy!".repeat(40000) + "zz!";
    let inOneAttempt = /^.*?a?b?(.)\1!/;
    shouldBe(isAnswered(inOneAttempt, subject), false);
    shouldBe(isAnswered(inOneAttempt, subject.slice(-300)), true);
    shouldBe(isAnswered(/a?b?(.)\1!/, subject), true);
    shouldBe(isAnswered(/(?:x|!){0,3}(.)\1!/, subject), true);
}

// What it remembers is bounded too. It can run out in the middle of any instruction, and then leaves the match to backtracking.
for (const group of [() => "(.?)", () => "(.{70}|)", i => `(?=(.)\\${i}?).`]) {
    let leftToBacktracking = 0;
    for (let count = 1; count <= 150; ++count) {
        const numbers = Array.from({ length: count }, (_, i) => i + 1);
        const texts = numbers.map(i => String.fromCharCode(0x100 + i).repeat(group(0).includes("70") ? 70 : 1));
        const answered = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
        const match = new RegExp(`^${numbers.map(group).join("")}${numbers.map(i => "\\" + i).join("")}$`).exec(texts.join("").repeat(2));
        if (String(match?.slice(1)) !== String(texts))
            throw new Error(`${count} times ${group(1)} did not match`);
        leftToBacktracking += $vm.regExpLinearEngineCounts().answeredByLinearEngine === answered;
    }
    if (!leftToBacktracking)
        throw new Error(`${group(1)} did not run out`);
}
