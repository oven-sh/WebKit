//@ skip unless $jitTests and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// This needs the usual thresholds, so that the inline caches are filled before the code is offered.
requiredTier = 2;

// A Thread that makes the same class again has other structures, for which the first one's code would only exit.
let copies = 0;
for (const access of ["object.value", "inlined(object)"]) {
    for (const hasOwnClass of [false, true]) {
        const [make, read] = new Function(`
            const inlined = object => object.value;
            return [() => new class { constructor() { this.value = 1; } }, object => ${access} * currentTier()]; // ${++copies}`)();
        noInline(read);
        const first = make();
        new Thread(read, { value: 1 }).join();
        shouldReachTier(access, () => read(first));
        new Thread(() => {
            const object = hasOwnClass ? make() : first;
            let hasTaken = false;
            shouldReachTier(access, () => {
                const tier = read(object);
                hasTaken ||= $vm.runsTakenCode(read);
                return tier;
            });
            shouldBe(hasTaken, !hasOwnClass);
        }).join();
    }
}
