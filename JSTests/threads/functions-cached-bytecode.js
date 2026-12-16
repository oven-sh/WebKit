//@ if $cloop or !$aot then skip else runBytecodeCacheNoAssertion("--useJSThreads=1", "--diskCachePayloadIsPersistentForTesting=1") end
load("./resources/harness.js", "caller relative");
load("./resources/lockstep.js", "caller relative");

// In the second run, the code of these functions, their names, their positions and the variables of their scopes are decoded
// when a thread first needs them.
const makers = [
    () => { let captured0 = 0; return function inner0(name) { return name ? eval(name) : new Error(captured0); }; },
    () => { let captured1 = 1; return function inner1(name) { return name ? eval(name) : new Error(captured1); }; },
    () => { let captured2 = 2; return function inner2(name) { return name ? eval(name) : new Error(captured2); }; },
    () => { let captured3 = 3; return function inner3(name) { return name ? eval(name) : new Error(captured3); }; },
    () => { let captured4 = 4; return function inner4(name) { return name ? eval(name) : new Error(captured4); }; },
    () => { let captured5 = 5; return function inner5(name) { return name ? eval(name) : new Error(captured5); }; },
    () => { let captured6 = 6; return function inner6(name) { return name ? eval(name) : new Error(captured6); }; },
    () => { let captured7 = 7; return function inner7(name) { return name ? eval(name) : new Error(captured7); }; },
];
const uses = [
    (f, n) => shouldBe(f.name, "inner" + n),
    (f, n) => assert(String(f).startsWith(`function inner${n}(name) {`)),
    (f, n) => shouldBe(f("captured" + n), n),
    (f, n) => shouldBe(f().line, n + 8),
];
raceOnEach(makers.length, n => makers[n], (make, thread, n) => {
    const f = make();
    for (let i = 0; i < uses.length; ++i)
        uses[(i + thread) % uses.length](f, n);
});
