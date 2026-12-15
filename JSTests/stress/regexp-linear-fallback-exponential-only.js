//@ skip if not $jitTests
//@ requireOptions("--useRegExpLinearFallbackForPolynomialTime=0", "--regExpStepsPerSliceForTesting=512", "--regExpLinearEngineTimeShare=0.25")
//@ runDefault
//@ run("image", "--useRegExpImageMode=1")

// Without protection from polynomial time, generated code counts only in the patterns that can take exponential time.

function check(source, subject, shouldPoll) {
    const before = $vm.regExpLinearEngineCounts().slicesOfBacktracking;
    // Another alternative and the end of the subject keep the search from skipping starts.
    new RegExp(`${source}|!`).exec(`${subject}\n0-;`);
    const polled = $vm.regExpLinearEngineCounts().slicesOfBacktracking > before;
    if (polled !== shouldPoll && jscOptions().useRegExpJIT)
        throw new Error(`/${source.slice(0, 50)}/ ${polled ? "polled" : "did not poll"}`);
}

const letters = "a".repeat(30);

for (const { source } of [/.?a*a*\d/, /(.*)a(.*)a(.*)a(.*);/, /(?=a*a*\d)/, /b*c*d*e*f*;|.?a*a*\d/, /.?a*a*b+c+d+e+f+g+/])
    check(source, letters, false);

for (const { source } of [/^(a+)+\d/, /^(?:a|aa)*\d/, /^(?=(?:a*){10}\d)/])
    check(source, letters, true);
for (const choice of ["a?", "a??", "a*", "(a)?", "(?:a|.a)", "(?:a|)", "a{0,2}", "(?:a(?=a)|a)"]) {
    const row = choice.repeat(14);
    for (const source of [`^${row}\\b\\B`, `^(?=${row}\\b\\B)`, `-|^${row}\\b\\B`])
        check(source, letters, true);
}

// There it counts everything, or it could take seconds to get from one turn or choice to the next.
check(/^(?:a*a*a*\d)+;/.source, letters, true);
check(`^a*a*a*\\d${"b?".repeat(14)}\\b\\B`, letters, true);
