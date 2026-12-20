//@ runDefault("--useConcurrentJIT=0")
//@ runDefault("--useConcurrentJIT=0", "--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A table of failed searches may be cleared memory or new pages, whatever the size of the subject and whether the search begins with it. Each has to be empty, also behind one that was full.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

for (const length of [100, 1000, 3000, 30000]) {
    const letters = "ab".repeat(length / 2);
    for (const end of ["", "!"]) {
        for (const subject of [letters + end, String.fromCharCode(0x436) + letters.slice(1) + end]) {
            const regExp = /(?:a|b|ab){0,64}!/;
            const global = /(?:a|b|ab){0,64}!/g;
            for (let i = 0; i < 3; ++i) {
                const match = regExp.exec(subject);
                shouldBe(match === null, !end, `exec, ${length}, ${i}`);
                if (end)
                    shouldBe(match.index + match[0].length, subject.length, `end of match, ${length}, ${i}`);
                shouldBe(subject.match(global)?.[0], match?.[0], `match(), ${length}, ${i}`);
            }
        }
    }
}
