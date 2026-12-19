//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// In each line the first attempts fail after trying many ways to split the letters. The search has to find the match behind them, and must not give up.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

const line = "a".repeat(40) + "cb";
const patterns = [/^.*(?:a|aa)*b.*$/gm, /^.*(?:a|aa)*b.*/gm, /^.*(?:a|aa)+(?:b|cb).*$/gm];

for (const newline of ["\n", "\r", " "]) {
    for (const lines of [1, 3, 20]) {
        const subject = Array(lines).fill(line).join(newline);
        for (const regExp of patterns) {
            const found = subject.match(regExp);
            shouldBe(found?.length, lines, `match() of ${regExp} in ${lines} lines`);
            shouldBe(found.every(match => match === line), true, `the matches of ${regExp} in ${lines} lines`);
        }
    }
}

// A search that begins inside a line finds nothing in the rest of it.
for (const regExp of patterns) {
    const subject = `${line}\n\n${line}\nx`;
    const places = [];
    for (let from = 0; from <= subject.length; ++from) {
        regExp.lastIndex = from;
        places.push(regExp.exec(subject)?.index ?? -1);
    }
    const second = line.length + 2;
    shouldBe(places.every((place, from) => place === (!from ? 0 : from <= second ? second : -1)), true, `exec() of ${regExp} from each place`);
}

// With s the match goes to the end of the subject.
{
    const subject = `x\n${line}\n${line}`;
    const regExp = /^.*(?:a|aa)*b.*$/gms;
    shouldBe(regExp.exec(subject)[0], subject, "exec() with s");
    regExp.lastIndex = 1;
    shouldBe(regExp.exec(subject).index, 2, "exec() with s from inside the first line");
    regExp.lastIndex = line.length + 4;
    shouldBe(regExp.exec(subject), null, "exec() with s from inside the last line");
}

// The same with a group around the first .*, which is matched as it is written.
{
    const pieces = ["a", "aa", "b", "c", "\n", "\n\n", "ab", "\r\n"];
    let seed = 1;
    const random = limit => (seed = seed * 48271 % 2147483647) % limit;
    for (let i = 0; i < 3000; ++i) {
        let subject = "";
        for (let length = random(12); length--;)
            subject += pieces[random(pieces.length)];
        const from = random(subject.length + 1);
        for (const [source, flags] of [["(?:a|aa)*b.*$", "gm"], ["(?:a|aa)*.*$", "gm"], ["(?:a|aa)+c.*", "gm"]]) {
            const enclosed = new RegExp("^.*" + source, flags);
            const written = new RegExp("^(.*)" + source, flags);
            enclosed.lastIndex = written.lastIndex = from;
            const actual = enclosed.exec(subject);
            const expected = written.exec(subject);
            shouldBe(actual && `${actual.index} ${actual[0]}`, expected && `${expected.index} ${expected[0]}`, `${enclosed} in ${JSON.stringify(subject)} from ${from}`);
        }
    }
}
