//@ runDefault("--useDFGJIT=0")

// The time between matches earns the non-backtracking engine nothing. On a slow or busy machine it only takes fewer steps in more time.
// The DFG would fold the matches.

load("./resources/regexp-linear-counts.js", "caller relative");

const regExp = /<(\w+)>.*?<\/\1>/;
const subject = Array.from({ length: 600 }, (_, i) => `<t${i}>`).join("") + "</t>";
for (let steps = 0; steps < 1e5;)
    steps += countsOf(() => regExp.test(subject)).stepsOfLinearEngine;

regExp.test(subject);
sleepSeconds(0.5);
const begin = preciseTime();
const steps = countsOf(() => regExp.test(subject)).stepsOfLinearEngine;
const secondsOfFastestStep = 2e-10;
shouldBeWithin(steps, 0, 1e5 + (preciseTime() - begin) * jscOptions().regExpLinearEngineTimeShare / secondsOfFastestStep, "steps");
