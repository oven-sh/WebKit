//@ requireOptions("--useRegExpSampleTimer=0", "--useRegExpSpareProcessor=0", "--regExpSampleInterval=20", "--regExpLinearEngineTimeShare=1", "--useConcurrentJIT=0", "--maximumRegExpTestInlineCodesize=2000")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")

// For ten intervals after a pause, the ticker takes it that the thread shares its processor, and suspends it only if it seems to be stuck.
const interval = 0.02;

function pause() {
    sleepSeconds(interval * 7);
}

// Of the last four, so that neither the first few suspensions nor one late tick decide.
function shouldEndSoon(what, rounds, prepare, attack) {
    const times = [];
    for (let round = 0; round < rounds; ++round) {
        const subject = prepare(round);
        // Inlined code leaves a rope to the slow path.
        /./.exec(subject);
        pause();
        const before = $vm.currentCPUTime();
        if (attack(subject))
            throw new Error(what + ": it has matched");
        times.push($vm.currentCPUTime() - before);
    }
    if (Math.min(...times.slice(-4)) > interval * 8)
        throw new Error(what + ": took " + times.join(", "));
}

const hostile = "a".repeat(5000) + "!";
const match = subject => /^(a*)a*a*a*[bc]/.exec(subject);
noInline(match);
shouldEndSoon("the same subject", 10, () => hostile, match);

// This looks like one long match, but must not cost a suspension each time.
const harmless = "a".repeat(20) + "!";
shouldEndSoon("behind a loop of short matches", 4, () => {
    for (let burst = 0; burst < 3; ++burst) {
        pause();
        for (const end = $vm.currentCPUTime() + interval * 6; $vm.currentCPUTime() < end;)
            match(harmless);
    }
    return hostile;
}, match);

const inlined = subject => /^a*a*a*a*[bc]/.test(subject);
noInline(inlined);
for (let i = 0; i < testLoopCount; ++i)
    inlined(i & 1 ? "ab" : "a!");
shouldEndSoon("an inlined test", 10, round => hostile + round, inlined);
