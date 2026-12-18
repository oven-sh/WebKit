//@ requireOptions("--regExpSampleInterval=1", "--regExpLinearEngineTimeShare=1")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("no-sample-timer", "--useRegExpSampleTimer=0")
//@ run("refused-sample-timer", "--refuseRegExpSampleTimerForTesting=1")

// Each thread has a racer of its own, which can be in the middle of a search when the thread ends.

function work() {
    const a = "a".repeat(60);
    for (let i = 0; i < 20; ++i) {
        if (/(a+)+b|(!\d+)/.exec(a + "!" + i)?.[2] !== "!" + i)
            return "wrong match";
    }
    const regExp = /a*b|a/g, subject = "a".repeat(2000000), { raced } = $vm.regExpLinearEngineCounts();
    while ($vm.regExpLinearEngineCounts().raced === raced) {
        if (!regExp.test(subject))
            return "no race";
    }
    return "done";
}

for (let round = 0; round < 3; ++round) {
    const count = 3;
    for (let i = 0; i < count; ++i)
        $.agent.start(`$.agent.report((${work})());`);
    const results = [work()];
    while (results.length <= count) {
        const report = $.agent.getReport();
        if (report)
            results.push(report);
        else
            $.agent.sleep(1);
    }
    if (results.some(result => result !== "done"))
        throw new Error(results.join());
}
