//@ runDefault("--useRegExpJIT=0", "--regExpLinearEngineTimeShare=0")

// The bytecode interpreter has to count whatever it can read again, and to go on where it was after each poll.

function slicesOf(regExp, subject, expectedIndex) {
    const before = $vm.regExpLinearEngineCounts();
    const index = regExp.exec(subject)?.index;
    const after = $vm.regExpLinearEngineCounts();
    if (index !== expectedIndex || after.answeredByLinearEngine !== before.answeredByLinearEngine)
        throw new Error(`${regExp} matched at ${index} instead of ${expectedIndex}, or not by backtracking`);
    return after.slicesOfBacktracking - before.slicesOfBacktracking;
}

// Each takes half a million steps or more in one kind of term, and a few thousand in all others.
function shouldCount(regExp, subject, expectedIndex) {
    const slices = slicesOf(regExp, subject, expectedIndex);
    if (slices < 100)
        throw new Error(`${regExp} counted only ${slices} slices`);
}

const a = count => "a".repeat(count);

// Runs.
shouldCount(/a*b/, a(1000) + "-b", 1001);
shouldCount(/a*?b/, a(1000) + "-b", 1001);

// Fixed counts.
for (const [atom, flags, character] of [
    ["a", "", "a"], ["a", "i", "a"], ["\\ud83d", "u", "\ud83d"], ["\u{1f600}", "u", "\u{1f600}"],
    ["\\w", "", "a"], ["\\w", "u", "a"], ["[^-]", "u", "a"], ["[\u{1f600}\u{1f602}]", "u", "\u{1f600}"],
]) {
    const run = count => character.repeat(count);
    const tooShort = "-".repeat(2000) + run(1400) + "-";
    shouldCount(new RegExp(`${atom}{1500}`, flags), tooShort + run(1500), tooShort.length);
    shouldCount(new RegExp(`(?<=${atom}{1500})`, flags), tooShort + run(1500), tooShort.length + run(1500).length);
    shouldCount(new RegExp(`${atom}{1000}[-!]`, flags), run(2000) + "-", run(1000).length);

    // What is not read is not counted.
    if (slicesOf(new RegExp(`${atom}{1000}`, flags), (character + "-").repeat(1000) + run(1000), run(1000).length + 1000) > 50)
        throw new Error(`${atom} counts too much`);
}

// Assertions.
shouldCount(/(?=a*)[-!]/, a(1500) + "-", 1500);
shouldCount(/(?<=a*)[-!]/, a(1500) + "-", 1500);
shouldCount(/(?!a+)/, a(1500), 1500);

// Backreferences.
for (const tail of ["", "\u3042"]) {
    shouldCount(/^(a{1000}).*?\1-/, a(3000) + "-" + tail, 0);
    shouldCount(/^(a{1000}b).*?\1/, a(1000) + "b" + a(2000) + "b" + tail, 0);
}

// Captures that each turn saves and clears.
shouldCount(new RegExp(`(?:a|b${"()".repeat(1000)})*[-!]`), a(40) + " -", 41);

// The line around an expression.
shouldCount(/.*a.*$/, a(1000) + "\na", 1001);
