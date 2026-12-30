//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=4")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// While optimized code is in a test() that does not end, another thread collects. A sticky one that goes on in its subject keeps it waiting.
const subject = Array(100000).fill("a").join("");
const state = { started: 0 };
const allFlags = ["", "g", "y"];
for (const flags of allFlags) {
    const search = new Function("regExp", `return text => { regExp.lastIndex = ${+(flags !== "y")}; regExp.test(text); return currentTier(); } // ${flags}`)(new RegExp("(?:a*a*a*c|x)", flags));
    noInline(search);
    new Thread(() => {
        try {
            shouldReachTier(`/${flags}`, () => search("aac"));
        } catch (error) {
            state.error = error;
        }
        Atomics.add(state, "started", 1);
        for (;;)
            search(subject);
    });
}
// Dense searches at the end of one subject say nothing about the start of the next.
new Thread(() => {
    "word ".repeat(20000).match(/\w+/g);
    const regExp = /a*a*a*c|x/y;
    Atomics.add(state, "started", 1);
    for (;;) {
        regExp.lastIndex = 1;
        regExp.exec(subject);
    }
});
while (Atomics.load(state, "started") <= allFlags.length) { }
if (state.error) {
    print(state.error);
    $vm.abort();
}

for (let i = 0; i < 5; ++i) {
    const refs = Array.from({ length: 100 }, () => new WeakRef({ }));
    releaseWeakRefs();
    fullGC();
    assert(refs.some(ref => !ref.deref()), "nothing was collected");
}
quit();
