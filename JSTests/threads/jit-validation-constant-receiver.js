//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--validateSharedAccesses=1")
//@ requireOptions("--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10", "--repatchBufferingCountdown=0") # The cache has to fill within twelve calls.
load("./resources/harness.js", "caller relative");

// A condition watches the constant receiver, so no test of it comes before that of its prototype, which cannot be watched while
// another thread is in the middle of one of its transitions. The getter then tests a third object.
const top = Object.defineProperty({ }, "text", { get: String.bind(null, new String("a")) });
const control = { middle: null, isOver: false };
const changer = new Thread(() => {
    while (!Atomics.load(control, "isOver")) {
        const middle = Atomics.exchange(control, "middle", null);
        for (let i = 0; middle && i < 100; ++i)
            middle["k" + i] = 1;
    }
});

function round(id)
{
    const middle = Object.create(top);
    const object = Object.create(middle);
    $vm.toCacheableDictionary(object);
    $vm.flattenDictionaryObject(object);
    const read = new Function("object", `return function read${id}() { return object.text; }`)(object);
    noInline(read);
    for (let i = 0; i < 14; ++i) {
        if (i === 12) {
            optimizeNextInvocation(read);
            Atomics.store(control, "middle", middle);
        }
        shouldBe(read(), "a");
    }
}
noDFG(round);

try {
    for (let id = 0; id < 300; ++id)
        round(id);
} finally {
    Atomics.store(control, "isOver", true);
}
changer.join();
