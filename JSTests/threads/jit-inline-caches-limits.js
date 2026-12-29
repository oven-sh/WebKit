//@ skip unless $jitTests and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useDFGJIT=0", "--thresholdForJITAfterWarmUp=10", "--jitMemoryReservationSize=268435456")
load("./resources/harness.js", "caller relative");

const shapes = (count, prototype) => Array.from({ length: count }, (_, i) => ({ __proto__: prototype, ["own" + i]: 0 }));
const plain = shapes(20, null).map(o => Object.assign(o, { x: 1 })), withSetter = shapes(9, { set x(_) { } });
let serial = 0;

// Gives a function that says how many of the objects still miss once the site has had time to learn them.
function makeSite(access) {
    const site = new Function("o", "k", "misses", `const count = misses(); ${access}; return misses() - count; // ${++serial}`);
    return (objects, key = "x") => {
        let count;
        for (let round = 0; round < 1000; ++round)
            count = objects.reduce((sum, o) => sum + site(o, key, $vm.missesOfInlineCaches), 0);
        return count;
    };
}

// A full site becomes megamorphic, and then has room for as many cases as before.
const store = makeSite("o.x = 1");
shouldBe(store(withSetter), 1);
shouldBe(store(plain), 0);
shouldBe(store(withSetter), 1);

// Without room for the megamorphic handler, a site keeps its cases and takes those whose code exists.
const query = makeSite("k in o");
shouldBe(query(plain.slice(0, 2)), 0);
plain.wide = true;
const wide = $vm.make16BitStringIfPossible("wide");
$vm.fillExecutablePool();
shouldBe(query(plain.slice(0, 1), wide), 1);
shouldBe(query(plain), 12);
