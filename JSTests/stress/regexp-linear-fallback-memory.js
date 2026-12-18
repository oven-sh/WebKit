//@ requireOptions("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1", "--regExpLinearMemoryLimit=500000")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

load("./resources/regexp-linear-counts.js", "caller relative");

const now = $vm.regExpLinearEngineCounts;

// Small matchers count toward the limit, and one that was dropped is built again.
const regExps = Array.from({ length: 40 }, (_, i) => new RegExp(`(?:a|c)a*b|!{1,${300 + i}}`));
for (const regExp of [...regExps, regExps[0]]) {
    shouldBeAnswered(regExp, scale => {
        if (regExp.exec("a".repeat(20000 * scale) + "!!b")?.[0] !== "!!")
            throw new Error(`${regExp} did not match`);
    });
    shouldBeWithin(now().bytesOfMatchers, 1, 700000, "bytes of matchers");
}

// Only a few of the searches that were abandoned keep their subjects.
const readsFar = /a*b|a/g;
for (let i = 0; i < 20; ++i) {
    const matches = ("a".repeat(200000) + i).matchAll(readsFar);
    for (let counts; counts?.answeredByLinearEngine !== 10 || counts.raced;)
        counts = countsOf(() => Array.from({ length: 10 }, () => matches.next().value.index));
    shouldBeWithin(now().subjectsKeptAlive, 1, 10, "subjects");
}

// In the end nothing is left.
for (let i = 0; now().subjectsKeptAlive || now().bytesOfMatchers; ++i) {
    shouldBeWithin(i, 0, 300, JSON.stringify(now()));
    fullGC();
    sleepSeconds(0.2);
}
shouldBeAnswered("after that", () => /^(a+){1,100000}$/.test("a".repeat(1000) + "!"));
