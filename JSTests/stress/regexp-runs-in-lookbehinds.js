//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// Searches in which a lookbehind reads the same run from every place. The interpreter needs many times as long for them, so compiled code keeps them for as many reads as that takes.

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(`${what}: expected ${expected} but got ${actual}`);
}

const letters = "a".repeat(2000);
shouldBe(/(?<=x{1,3}\w{1,3}[^\n]*)/.exec(letters), null, "no text in front");
shouldBe(/(?<=x\w{1,3}[^\n]*)\d/.exec(letters + "1"), null, "a digit behind");
shouldBe(/(?<=\w?[^\n]{1,3}\w*[^\n]{2})\b/.exec(letters)?.index, 2000, "the end of a word");
shouldBe(/(?<=x{1,3}\w{1,3}[^\n]*)/.exec("\n" + letters + "xa")?.index, 2003, "at the end");
shouldBe(/(?<=x\w{1,3}[^\n]*)\d/.exec("xa" + letters + "1")?.index, 2002, "at the begin");
shouldBe(/(?<=x{1,3}(\w{1,3})[^\n]*)\d/.exec("xabcd" + letters + "1")?.[1], "a", "its group");

// Ways that multiply with every turn still go to the interpreter, which remembers them.
shouldBe(/(?:(?:\w+(?<!b[^\n]*))+)+;/.exec(letters + "!"), null, "many ways");
shouldBe(/(?:(?:\w+(?<!b[^\n]*))+)+;/.exec(letters + ";")?.[0].length, 2001, "one of many ways");
