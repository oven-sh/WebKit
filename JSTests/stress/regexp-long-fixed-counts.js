//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A long fixed number of characters is read as a run is.

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

const at = match => match && [match.index, ...match.map(text => text.length)];
for (const count of [255, 256, 257, 1000]) {
    const letters = "a".repeat(count), one = new RegExp(`[ab]{${count}}`), last = new RegExp(`x(a{${count}})([^b]{2})$`);
    shouldBe(at(one.exec(letters.slice(1))), null, `one too few, ${count}`);
    shouldBe(at(one.exec("c" + letters)), [1, count], `as many, ${count}`);
    shouldBe(at(one.exec(letters + "b")), [0, count], `one more, ${count}`);
    shouldBe(at(last.exec("x" + letters.slice(1) + "x" + letters + "cd")), [count, count + 3, count, 2], `behind a shorter one, ${count}`);
    shouldBe(at(new RegExp(`(?:a{${count}}|b)+c`).exec(letters + "b" + letters + letters + "c")), [0, 3 * count + 2], `in a loop, ${count}`);
    shouldBe(at(new RegExp(`(?<=x.{${count}})a`).exec("x" + letters + "a")), [count + 1, 1], `behind, ${count}`);
    shouldBe(at(new RegExp(`\\u{1f600}{${count}}a`, "u").exec("\u{1f600}".repeat(count + 1) + "a")), [2, 2 * count + 1], `pairs, ${count}`);
}
