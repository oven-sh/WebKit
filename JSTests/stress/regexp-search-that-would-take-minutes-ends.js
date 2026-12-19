//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A search that does a limited work at each place goes on behind the limit on turns only where it comes to its end soon.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

// Sixty thousand turns from each of half a million places.
const run = "ab".repeat(500000);
shouldBe(/(?:ab?){1,60000}$/m.exec(run + ";"), null, "no end of a line");

// This is as long, but nearly every attempt ends soon.
shouldBe(/(?:ab?){1,60000}$/m.exec(("ab".repeat(20) + ";").repeat(20000) + "ab")?.index, 820000, "short attempts");

// One attempt that reads two billion characters in a few steps. What it reads is not counted as turns.
shouldBe(/(?:ab?(?=[^;]*;)){1,60000}c/.exec("a".repeat(60000) + "c;")?.[0].length, 60001, "long reads");

// The same turns count with compiled code and without. These are more than a hundred million, and would come to just under two and a half billion if the match stood at the end.
{
    const letters = "a".repeat(70000);
    const subject = letters + "e" + "a".repeat(1120000);
    const match = /(?:ab?){0,2000}e/.exec(subject);
    shouldBe(match?.index, 68000, "two thousand turns from each place");
    shouldBe(match[0].length, 2001, "length behind many turns");
}

// One attempt of thirty million turns, which need more memory than the interpreter keeps for them.
shouldBe(/x(?:ac(?=b)|ac|d?)*/.exec("x" + "ac".repeat(30000000))?.[0].length, 60000001, "a long attempt");
