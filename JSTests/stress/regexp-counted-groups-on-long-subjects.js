//@ runDefault("--useDollarVM=1")
//@ runDefault("--useDollarVM=1", "--useRegExpJIT=0")
//@ runDefault("--useDollarVM=1", "--useRegExpImageMode=1")

// Counted groups on subjects where no search comes twice to the same place with the same count, and on subjects where that changes on the way.
function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(`${what}: expected ${expected} but got ${actual}`);
}

const answer = match => match ? `${match.index},${match[0].length},${match.slice(1)}` : "none";

function check(source, subject, expected) {
    for (const flags of ["", "gm"]) {
        const regExp = new RegExp(source, flags);
        shouldBe(answer(regExp.exec(subject)), expected, `/${source}/${flags} on ${subject.length} characters`);
        regExp.lastIndex = 0;
        shouldBe(regExp.test(subject), expected !== "none", `/${source}/${flags} tested`);
    }
}

const length = 2000;
const run = "a".repeat(length);
for (const body of ["a|ab", "ab?", "a|b|ab"]) {
    // No match, and one that only the last starts can make.
    check(`(?:${body}){1,200}$`, run + "!", "none");
    check(`(?:${body}){1,200}$`, run, `${length - 200},200,`);
    check(`(${body}){1,200}$`, run, `${length - 200},200,a`);
    check(`(?:${body}){200}e`, run + "e", `${length - 200},201,`);
    check(`(?:${body}){1,200}e`, "ab".repeat(length / 2) + "\u0436e" + run + "e", `${2 * length + 2 - 200},201,`);
}

// Compiled code is through with these before the interpreter has made its table.
for (const body of ["a|ab", "a|b|ab"]) {
    const regExp = new RegExp(`(?:${body}){2,200}$`);
    shouldBe(answer(regExp.exec("a".repeat(600))), "400,200,", "a subject of middling length");
    shouldBe($vm.regExpMatchesBehindReadLimit(regExp) ?? 0, 0, "searches left to the interpreter");
}

// What every match holds is missing from some place on, but an alternative that is tried at the first place alone, or an empty match at the end, does not need it.
check("^(?:a|ab){1,200}x|(?:a|ab){1,200}!", run + "!", `${length - 200},201,`);
check("^(?:a|ab){1,200}x|(?:a|ab){1,200}!", run, "none");
check("^(?:a|ab){1,200}x|(?:a|ab){1,200}!", "a".repeat(100) + "x" + run, "0,101,");
check("^(?:a|ab){1,1500}x|(?:a|ab){1,200}!", "a".repeat(1400) + "x" + run, "0,1401,");
check("(?:a|ab){1,200}$|$", run + "!", `${length + 1},0,`);
check("(?:a|ab){1,200}!|(?:a|ab){1,200}$", run + "!" + run, `${length - 200},201,`);
check("(?:a|ab){1,200}[!?]$", run + "!" + run + "?", `${2 * length + 1 - 200},201,`);

// A sticky search has one start, and a line has its own.
const sticky = /(?:a|ab){1,200}$/y;
sticky.lastIndex = length - 200;
shouldBe(answer(sticky.exec(run)), `${length - 200},200,`, "sticky, at the place of the match");
sticky.lastIndex = length - 201;
shouldBe(answer(sticky.exec(run)), "none", "sticky, in front of the match");
check("^(?:a|ab){1,200}$", run, "none");
check("(?<=c)(?:a|ab){1,200}$", run + "c" + "a".repeat(150), `${length + 1},150,`);

// From a place in the middle on, the same searches come again and again. Without the table they would be far more than any limit.
for (const unit of ["a", "ab"]) {
    const quiet = unit.repeat(length / unit.length) + "#";
    check("(?:a|b|ab){1,200}(?:a|aa){1,200}!", quiet + "a".repeat(120), "none");
    check("(?:a|b|ab){1,200}(?:a|aa){1,200}!", quiet + "a".repeat(120) + "!", `${quiet.length},121,`);
    // The same where every match has one size.
    check("(?:ab|aa|ba){60}!", quiet + "a".repeat(400), "none");
    check("(?:ab|aa|ba){60}!", quiet + "a".repeat(400) + "!", `${quiet.length + 280},121,`);
    const sticky = /(?:a|b|ab){1,200}(?:a|aa){1,200}!/y;
    for (const [end, lastIndex, expected] of [["", 0, "none"], ["!", -1, "none"], ["!", 0, `${quiet.length},121,`], ["!", 20, `${quiet.length + 20},101,`]]) {
        sticky.lastIndex = quiet.length + lastIndex;
        shouldBe(answer(sticky.exec(quiet + "a".repeat(120) + end)), expected, `sticky, ${lastIndex} characters behind the change`);
    }
}

// The kind of the subject changes several times, so the search changes between compiled code and the table.
for (const unit of ["a", "ab"]) {
    const part = unit.repeat(length / unit.length) + "#" + "a".repeat(120) + "#";
    const subject = part.repeat(4);
    check("(?:a|b|ab){1,200}(?:a|aa){1,200}!", subject, "none");
    check("(?:a|b|ab){1,200}(?:a|aa){1,200}!", subject + part.slice(0, -1) + "!", `${subject.length + length + 1},121,`);
}

// The work at each place is limited here. The table saves most of it, some of it or nothing.
for (const [source, unit, end, index, found] of [
    ["b?(?:x?a){1,500}?$", "xa", "", 2 * length - 1000, 1000],
    ["(?:ab?){1,90}$", "a", "", length - 90, 90],
    ["a(?:\\w{1,3} ?){2,5}$", "a", "", length - 16, 16],
    ["((?:\\\\{2}){0,64})(\\\\?)\\|", "\\", "|", length - 129, 130],
    ["(?:\\w|\\s){0,90}(?:b|ba){2,90}c", "ab ", "bbac", 3 * length - 90, 94],
]) {
    const subject = unit.repeat(length);
    for (const flags of ["", "g"]) {
        const regExp = new RegExp(source, flags);
        const match = regExp.exec(subject + end);
        shouldBe(match?.index, index, `index of /${source}/${flags}`);
        shouldBe(match[0].length, found, `length of /${source}/${flags}`);
        regExp.lastIndex = 0;
        shouldBe(regExp.exec(subject + "#"), null, `/${source}/${flags} without a match`);
        shouldBe(regExp.exec("\u0436" + subject + end)?.index, index + 1, `index of /${source}/${flags} on wide characters`);
    }
}
