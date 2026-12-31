//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1")
//@ run("default")
//@ run("code-for-each-vm", "--useSharedOptimizedCode=0")
load("./resources/harness.js", "caller relative");

// Hundreds of VMs have hundreds of plans each. It takes many times as long if a collection looks at all plans for each VM.
const isSlow = $vm.assertEnabled() || $vm.asanEnabled();
const functions = Array.from({ length: isSlow ? 30 : 300 }, (_, i) => new Function("o", `return { a: o.a + ${i} & 1023, b: [o.a] }`));
const rounds = 2000;
const gate = { missing: isSlow ? 60 : 300 };

function work()
{
    // A backlog of Threads that never wait would run on few VMs.
    if (Atomics.sub(gate, "missing", 1) === 1)
        Atomics.notify(gate, "missing");
    for (let missing; missing = Atomics.load(gate, "missing");)
        Atomics.wait(gate, "missing", missing);

    let object = { a: 0 };
    for (let round = 0; round < rounds; round++) {
        for (const func of functions)
            object = func(object);
    }
    return object.a;
}

asyncTest(async () => {
    for (const result of await Promise.all(Array.from({ length: gate.missing }, () => new Thread(work).asyncJoin())))
        shouldBe(result, rounds * functions.length * (functions.length - 1) / 2 & 1023);
});
