//@ requireOptions("--regExpSampleInterval=1000000", "--regExpHeadStart=0")
//@ runDefault
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpJIT=0")

// Nothing is raced, so these reach Yarr::matchLimit, and are made again with a table of failed searches.

load("./resources/regexp-linear-counts.js", "caller relative");

function check(regExp, subject, { needsLastTurn }) {
    // Behind its first match, the pattern has left the JIT.
    for (const matches of [() => regExp.test(subject), () => regExp.exec(subject)?.[0] === subject]) {
        const counts = countsOf(() => shouldBeWithin(matches(), true, true, regExp));
        shouldBeWithin(counts.answeredByLinearEngine, needsLastTurn, needsLastTurn, `answers for ${regExp}`);
        shouldBeWithin(counts.stepsOfLinearEngine, 0, needsLastTurn ? Infinity : 0, `steps for ${regExp}`);
    }
}

const a = count => "a".repeat(count);
const word = length => Array.from({ length }, (_, i) => String.fromCharCode(97 + (i * i * 7 + (i >> 3) * 5 + (i >> 7)) % 26)).join("");

// The table goes first, so that what it can answer takes no longer than without the non-backtracking engine.
check(/^(?:(a+)+[bc]|a+!)/, a(60) + "!", { needsLastTurn: false });

// It has to know where this group ends, whatever the op of the reference holds for its trap.
check(/^(a+)a*-(?:a|a)*$(?<=-\1)/, a(42) + "-" + a(40), { needsLastTurn: false });

// It gives this one up.
check(/^(?:(a+)+\1[bc]|a+!)/, a(200) + "!", { needsLastTurn: true });

// From their second match on, a flat program gives these up within milliseconds. The last turn must not make the attack much stronger. The JIT declines the second.
for (const regExp of [/^(\w+\s?)+\1$/, /^(?:x?){2}(\w+\s?)+\1$/]) {
    regExp.test(`0${word(700)}_`);
    const { stepsOfLinearEngine } = countsOf(() => regExp.test(`1${word(700)}_`));
    shouldBeWithin(stepsOfLinearEngine, 1, 1.1 * jscOptions().regExpStepsOfEarlyLastTurn, `steps for ${regExp}`);
}

// This one matches, and needs more than an early last turn to find that. It gets more also when it has left the JIT, or its answer would change.
if (jscOptions().useRegExpJIT && !jscOptions().useRegExpImageMode) {
    const regExp = /^(?:(\w+\s?)+\1!|(\w)\w*\2!)/;
    for (const end of "01") {
        const { stepsOfLinearEngine } = countsOf(() => shouldBeWithin(regExp.test(`${end}${word(700)}${end}!`), true, true, regExp));
        shouldBeWithin(stepsOfLinearEngine, 1.1 * jscOptions().regExpStepsOfEarlyLastTurn, Infinity, "steps");
    }
}
