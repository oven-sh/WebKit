//@ skip if !$aot
//@ requireOptions("--useRegExpImageMode=1", "--useRegExpJIT=0", "--useRegExpLinearEngineClock=0", "--maxRegExpStackSize=1048576")
//@ run("goes-on", "--regExpLinearEngineTimeShare=0")
//@ run("is-cut-short", "--regExpLinearEngineTimeShare=1000")

// Each case does one kind of work that a flat program has to count, and too little of any other to reach its slices.
const goesOn = !jscOptions().regExpLinearEngineTimeShare;

function check(regExp, subject, expectedLengths, leastSlices = 1) {
    const before = $vm.regExpLinearEngineCounts();
    const match = regExp.exec(subject);
    const after = $vm.regExpLinearEngineCounts();
    const lengths = match && match.map(text => text?.length);
    if (JSON.stringify(lengths) !== JSON.stringify(expectedLengths))
        throw new Error(regExp + " found " + JSON.stringify(lengths));
    if (after.overBudget - before.overBudget !== 1)
        throw new Error(regExp + " polled as " + (after.overBudget - before.overBudget) + " matches");
    const slices = after.slicesOfBacktracking - before.slicesOfBacktracking;
    if (goesOn && slices < leastSlices)
        throw new Error(regExp + " counted " + slices + " slices");
}

const pair = "\u{1F600}";
const a = count => "a".repeat(count);
const pairs = count => pair.repeat(count);

// A lookbehind of no fixed size needs the full machine.
function checkOnEachMachine(regExp, subject, expectedLengths, leastSlices) {
    for (const tail of ["", "(?<!~+)"]) {
        for (const text of [subject, $vm.make16BitStringIfPossible(subject)])
            check(new RegExp(regExp.source + tail, regExp.flags), text, expectedLengths, leastSlices);
    }
}

// Steps.
checkOnEachMachine(/\b\B/, a(20000), null);
checkOnEachMachine(/^(?:ab)*/, "ab".repeat(2000), [4000]);
checkOnEachMachine(/^(?:a[bc]){2000}\B/, "ab".repeat(2000), null);

// Runs.
checkOnEachMachine(/^a*[bc]/, a(20000), null);
checkOnEachMachine(/^[ab]{20000}\B/, a(20000), null);
checkOnEachMachine(/^\w*?[bc]/, a(20000), null);
checkOnEachMachine(/^\w*?[bc]\b/, "b" + a(20000) + "bc", [20003]);
checkOnEachMachine(/^(?=a*)/, a(20000), [0]);
checkOnEachMachine(/^(?:(?=(a*))a|\w)/, a(20000), [1, 20000]);
check(/^.{20000}\b/u, pairs(20000), null);
check(/^.{20001}/u, pairs(20000), null);
check(/^.{0,20000}[bc]/u, pairs(20000), null);
check(/^.*?[bc]/u, pairs(20000), null);

// Backreferences.
checkOnEachMachine(/^(a+)-\1\1\1\B/, a(2000) + "-" + a(6000), null);
checkOnEachMachine(/^(a+)-(?!\1)(?!\1)(?!\1)/, a(2000) + "-" + a(1999) + "b", [2001, 2000]);
check(/^([^-]+)-\1\1\1\b/u, pairs(1000) + "-" + pairs(3000), null);
check(/^([^-]+)-(?!\1)(?!\1)(?!\1)/u, pairs(1000) + "-" + pairs(999) + "bb", [2001, 2000]);
check(/^(a+)(?<=\1)(?<=\1)(?<=\1)/, a(2000), [2000, 2000]);
const allDifferent = String.fromCharCode(...Array.from({ length: 4000 }, (_, i) => 0x4e00 + i));
check(/(.).*\1/, allDifferent, null, 1000);
check(/(.).*?\1\b/, allDifferent.repeat(2), null, 6000);

// Walks through the table of failed searches.
checkOnEachMachine(/^ *? {0,3000}\b/, " ".repeat(3000), null, 600);
checkOnEachMachine(/^ * {0,3000}?\b/, " ".repeat(3000), null, 600);
checkOnEachMachine(/^ * {0,3000}\b/, " ".repeat(3000), null, 600);
checkOnEachMachine(/^ *? {0,3000}?\b/, " ".repeat(6000), null, 2000);

// Where one machine hands over to another, that goes on with the same match.
check(/^(?:.*?\/)?[^\/]*\.pem$/, "a/".repeat(20) + a(20000) + ".pem!", null);
check(/^(?: |x)*? {0,3000}\b/, " ".repeat(3000), null, 600);
check(/x(?:a?b?)*/, "x" + "ab".repeat(1000000), [2000001], 1000);
check(/^(?:a+|b)*$/, "ab".repeat(100000), [200000]);
check(/(?:a|\w)+?-xyz/, a(25) + " a-xyz", [5]);

// The table tells that the JIT would reach matchLimit.
checkOnEachMachine(/^(?:(a+)+b|a*!)/, a(100) + "!", [101, undefined]);
checkOnEachMachine(/^(?:(a+)+\1b|a*!)/, a(100) + "!", [101, undefined]);
checkOnEachMachine(/^(a+)+$/, a(100) + "!", null);

// An enclosure does not count what it reads, so it must not read a line again for each attempt.
check(/.*a.*$/, a(2000000) + "\nbab", [3]);
