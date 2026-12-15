//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0", "--regExpSampleInterval=1000000", "--regExpHeadStart=0")

// A flat program gives these up within a millisecond or so. Nothing is raced, so all steps are those of last turns.

load("./resources/regexp-linear-counts.js", "caller relative");

// Without the ahead-of-time compiler the option changes nothing.
if ($vm.aotBuiltinMismatches) {
    // The engine takes quadratic time for this. That must not make the attack a hundred times as strong.
    const word = Array.from({ length: 3000 }, (_, i) => String.fromCharCode(97 + (i * i * 7 + (i >> 3) * 5 + (i >> 7)) % 26)).join("");
    const counts = countsOf(() => /^(\w+\s?)+\1$/.test(word));
    shouldBeWithin(counts.givenUp, 1, 1, "matches that were given up");
    shouldBeWithin(counts.stepsOfLinearEngine, 1, 3e6, "steps");

    // The last turns of a search share what they find out about its subject.
    const letters = "a".repeat(200) + "b!";
    const stepsOfFirst = countsOf(() => /(\w+\s?)+\1!|\w/.exec(letters)).stepsOfLinearEngine;
    let rest;
    const search = countsOf(() => rest = letters.replace(/(\w+\s?)+\1!|\w/g, ""));
    shouldBeWithin(rest.length, 1, 1, "characters that are left");
    shouldBeWithin(search.answeredByLinearEngine, 100, 202, "last turns");
    shouldBeWithin(search.stepsOfLinearEngine, 1, 4 * stepsOfFirst, "steps of a search");
}
