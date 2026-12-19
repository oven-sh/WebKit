//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// These have too many states for a table of failed searches, so the interpreter counts their turns without one. It looks at the traps of the VM after some million steps and goes on from where it stands.
// What stands in front of the subject moves the place in the search where that happens.

const answer = (match, offset) => match && JSON.stringify([match.index - offset, ...match]);

for (const [regExp, unit, count, end] of [
    [/(?:(a)b|a(b?)|c){3,5000}?d/, "ab", 18, "cabad"],
    [/(?:(a)b?c?|a|b){3,5000}d/, "ab", 12, "abcabd"],
    [/(?:(a)(?=(b?))b??|b|ab){3,5000}d/, "ab", 12, "cababd"],
    [/(?:(a)b|a(b?)|\u{1f600}){3,5000}d/u, "ab", 18, "a\u{1f600}abad"],
]) {
    const expected = answer(regExp.exec(end), 0);
    for (let i = 0; i < 6; ++i) {
        const front = "a;b;".repeat(37 * i) + unit.repeat(count) + ";";
        const actual = answer(regExp.exec(front + end), front.length);
        if (expected === null || actual !== expected)
            throw new Error(`${regExp} behind ${front.length} characters: expected ${expected} but got ${actual}`);
    }
}
