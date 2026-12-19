//@ runDefault("--useConcurrentJIT=0")
//@ runDefault("--useConcurrentJIT=0", "--useRegExpImageMode=1")

// The table of failed searches finishes the first search. So the next search of a subject of the same length begins with the table, but there the table doesn't help. It may be the first one
// with characters of that size, or the first that asks for the groups, or that doesn't.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const length = 4000;
const helped = "ab".repeat(length / 2).slice(0, length - 2) + "#!";
const notHelped = ("ab".repeat(length / 2 - 100) + "a".repeat(200)).slice(0, length - 1) + "!";
const widen = subject => "ж" + subject.slice(1);

const ways = {
    exec(regExp, subject, index) {
        const match = regExp.exec(subject);
        shouldBe(match?.index, index, `index of ${regExp}`);
        shouldBe(match?.[0], index === undefined ? undefined : subject.slice(index), `match of ${regExp}`);
    },
    test(regExp, subject, index) {
        shouldBe(regExp.test(subject), index !== undefined, `test with ${regExp}`);
    },
    match(regExp, subject, index) {
        shouldBe(subject.match(regExp)?.[0], index === undefined ? undefined : subject.slice(index), `match() with ${regExp}`);
    },
    replace(regExp, subject, index) {
        shouldBe(subject.replace(regExp, ""), subject.slice(0, index), `replace with ${regExp}`);
    },
};

let number = 0;
for (const [source, flags] of [["(?:a|ab){1,200}!", ""], ["(?:(a)|(ab)){1,200}!", "g"]]) {
    for (const first in ways) {
        for (const second in ways) {
            for (const firstIsWide of [false, true]) {
                for (const secondIsWide of [false, true]) {
                    // Objects with the same pattern share their code, so each round has a pattern of its own.
                    const regExp = new RegExp(`${source}(?:${number++}){0}`, flags);
                    const run = (way, subject, index) => {
                        regExp.lastIndex = 0;
                        ways[way](regExp, subject, index);
                    };
                    run(first, firstIsWide ? widen(helped) : helped, undefined);
                    for (let i = 0; i < 2; ++i)
                        run(second, secondIsWide ? widen(notHelped) : notHelped, length - 202);
                    run(first, firstIsWide ? widen(helped) : helped, undefined);
                }
            }
        }
    }
}
