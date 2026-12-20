//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// What an earlier search has found out about a subject may make the next one faster, but not change its answer.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

for (const [pattern, unit, letters, expected] of [
    ["(?:([m-p]+)\\1){2,}!", "mn", 151, 3],
    ["(?:([m-p]*([mn]))\\1){2,}$", "mn", 107, 3],
]) {
    const text = unit.repeat(letters).slice(0, letters) + (pattern.endsWith("!") ? "!" : "");
    const regExp = new RegExp(pattern);
    for (let i = 0; i < 3; ++i)
        shouldBe(regExp.exec(text)?.index ?? null, expected, `${regExp}, search ${i}`);
    shouldBe(regExp.test(text), true, `${regExp}, test()`);
    shouldBe(new RegExp(pattern).exec(text)?.index ?? null, expected, `${regExp}, a new object`);
    shouldBe(regExp.exec(text.slice(unit.length))?.index ?? null, expected - unit.length, `${regExp}, a shorter subject`);
    shouldBe(regExp.exec(text)?.index ?? null, expected, `${regExp}, behind the shorter subject`);
}
