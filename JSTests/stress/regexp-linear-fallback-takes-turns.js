//@ runDefault
//@ run("image", "--useRegExpImageMode=1")

// Which engine gets the matches of a global search. It counts them, so a search need not run until its time would show.

function nextMatches(regExp, subject, count) {
    const before = $vm.regExpLinearEngineCounts();
    for (let i = 0; i < count; ++i) {
        if (!regExp.exec(subject))
            throw new Error(`${regExp}: only ${i} matches`);
    }
    const counts = $vm.regExpLinearEngineCounts();
    for (const name in counts)
        counts[name] -= before[name];
    return counts;
}

function shouldBeWithin(actual, least, most, what) {
    if (!(actual >= least && actual <= most))
        throw new Error(`${what}: expected ${least} to ${most} but got ${actual}`);
}

// The first match costs the table many times what backtracking wastes on one, and the others little.
const lookingAheadThrough = count => new RegExp(`9(?=((?:${Array.from({ length: count }, (_, i) => String.fromCharCode(0xa0 + i)).join("|")}|9)*))`, "g");
shouldBeWithin(nextMatches(/<(\w+)>.*?<\/\1>/g, "<a><b></b>".repeat(600), 500).overBudget, 1, 250, "unclosed tags");
shouldBeWithin(nextMatches(/(.)(?=.*\1)/g, "ab".repeat(2000), 500).overBudget, 1, 250, "repeated characters");
shouldBeWithin(nextMatches(lookingAheadThrough(64), "9".repeat(3000), 500).overBudget, 1, 250, "wide lookahead");
// The same where no match reads a large part of the subject.
shouldBeWithin(nextMatches(/(.)(?=.*\1)/g, "ab".repeat(2000).padEnd(24000, "\n"), 500).overBudget, 1, 250, "repeated characters in a line");
shouldBeWithin(nextMatches(lookingAheadThrough(20), `${"9".repeat(1000)}\n`.repeat(20), 1500).stepsOfLinearEngine, 1, 6e6, "wide lookahead in lines");
