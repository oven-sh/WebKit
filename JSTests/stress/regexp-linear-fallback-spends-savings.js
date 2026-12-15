//@ runDefault

// The table has saved up enough for its first match only when backtracking has wasted more than a subject with backreferences may.
// It still gets to spend that.

const regExp = /(.).*\1;|!/g;
const subject = Array.from({ length: 16000 }, (_, i) => String.fromCharCode(65 + i % 28) + (i % 50 ? "" : "!")).join("") + "-;";
for (let i = 0; i < 60; ++i) {
    const index = regExp.exec(subject)?.index;
    if (index !== 51 * i + 1)
        throw new Error(`match ${i} is at ${index}`);
}
if (!$vm.regExpLinearEngineCounts().answeredByLinearEngine)
    throw new Error("the subject was left to backtracking");
