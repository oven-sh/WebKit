//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--validateSharedAccesses=1", "--usePolyvariantDevirtualization=0")
//@ requireOptions("--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=100", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100")
load("./resources/harness.js", "caller relative");

// The test of the structure in a write answers the polymorphic read behind it.
class A { x = 0; method() { return 1; } }
class B { method() { return 2; } }
const call = object => object.method();
const storeAndCall = object => { object.x = 1; return call(object); };
noInline(storeAndCall);

const a = new A;
for (let i = 0; i < 300; ++i)
    shouldBe(call(a) + call(new B), 3);
$vm.makeStructureUnwatchable(a);
for (let i = 0; i < 20000; ++i)
    shouldBe(storeAndCall(a), 1);
