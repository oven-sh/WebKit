//@ skip unless $jitTests and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0", "--numberOfGCMarkers=1", "--forceCodeBlockToJettisonDueToOldAge=1", "--maxCodeBlocksToAgeOutWithThreads=100")
load("./resources/harness.js", "caller relative");

function makeWithTwoCopies(count) {
    const functions = Array.from({ length: count }, () => new Function(`// ${Math.random()}`));
    const callAll = () => functions.forEach(func => func());
    callAll();
    new Thread(callAll).join();
    return () => functions.filter(func => $vm.profilesFor(func) !== undefined).length;
}

// Each collection drops some.
const numberLeft = makeWithTwoCopies(500);
for (let round = 0; round < 3; ++round) {
    const before = numberLeft();
    fullGC();
    const dropped = before - numberLeft();
    assert(dropped > 25 && dropped < 75, `${dropped} functions were dropped`);
}

// Nobody waits for an idle one.
idleFullGC();
idleFullGC();
assert(numberLeft() < 50, `${numberLeft()} functions are left`);
