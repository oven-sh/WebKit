//@ runDefault("--useRegExpJIT=0", "--useRegExpFlatProgram=0", "--useRegExpLinearFallback=0")

// The interpreter releases adjacent pools together. Those that it keeps for the next match, and those of other threads, lie among them.
function matchDeeply()
{
    const small = /^(?:(a)|b)*c/;
    const mixed = new RegExp("^(?:(a)|(?:b" + "(x)?".repeat(200) + ")+)*c");
    for (let i = 0; i < 20; ++i) {
        for (const [regExp, turns] of [[small, 5000], [small, 100], [mixed, 100], [mixed, 1]]) {
            const subject = "ab".repeat(turns + i) + "ac";
            const match = regExp.exec(subject);
            if (match?.[0] !== subject || match[1] !== "a")
                return "wrong match of " + subject.length + " characters";
        }
    }
    return "done";
}

function shouldBeDone(report)
{
    if (report !== "done")
        throw new Error(report);
}

shouldBeDone(matchDeeply());

const numberOfAgents = 3;
for (let i = 0; i < numberOfAgents; ++i)
    $.agent.start("$.agent.report((" + matchDeeply + ")());");
for (let i = 0; i < numberOfAgents; ++i)
    shouldBeDone(waitForReport());
