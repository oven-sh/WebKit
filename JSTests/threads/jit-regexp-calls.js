//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=4", "--zeroExecutableMemoryOnFree=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Optimized code runs the machine code of a RegExp without going through C++.

function define(expression)
{
    const func = new Function("regExp, subject, expected", `return ${expression} === expected ? +currentTier() : -1; // ${define.count = -~define.count}`);
    noInline(func);
    return func;
}

// join() would run a Thread that has not started on the joiner's VM.
function start(func)
{
    const started = new Latch, thread = new Thread(() => (started.open(), func()));
    started.wait();
    return thread;
}

// A match of two constants is still recorded for the thread and the realm that make it, and for no other.
const realm = createGlobalObject(), matchInRealm = realm.eval("subject => /e+a/.test(subject)");
for (const [expression, expected] of [['/o+l/.test("folded")', true], ['/o+l/.exec("folded")[0]', "ol"], ['"folded".search(/o+l/)', 1], ['"folded".replace(/o+l/, "a")', "faded"]]) {
    const func = define(expression), other = /t+h/;
    function check()
    {
        other.test("other");
        matchInRealm("realm");
        const tier = func(null, null, expected);
        shouldBe(RegExp.lastMatch, "ol");
        shouldBe(realm.RegExp.lastMatch, "ea");
        return tier;
    }
    noDFG(check);
    noInline(check);
    // The compiler can only fold once the original RegExp has code.
    shouldReachTier(expression, check, 100000);
    /m+a/.test("main");
    start(() => shouldReachTier(expression, check, 100000)).join();
    shouldBe(RegExp.lastMatch, "ma");
}

// The thread that has made a RegExp drops its code while another is in a search with it.
async function testDroppedCode()
{
    const func = define("regExp.test(subject)"), regExps = [/a*a*[bc]/, /a*a*[bd]/], subject = "a".repeat(300), state = { searches: 0, tier: 0, isOver: false };
    const thread = start(() => {
        try {
            shouldReachTier("a search", () => func(regExps[regExps.turn ^= 1], "ab", true), 100000);
            while (!Atomics.load(state, "isOver")) {
                state.tier = Math.max(state.tier, checkedTier(func(regExps[0], subject, false)));
                Atomics.add(state, "searches", 1);
            }
        } finally {
            Atomics.store(state, "searches", Infinity);
        }
    });
    for (let round = 0; round < 4; ++round) {
        for (let i = 0; i < 50; ++i)
            regExps.forEach(regExp => assert(regExp.test("ab")));
        for (const until = Atomics.load(state, "searches") + 2; Atomics.load(state, "searches") < until;) { }
        $vm.shrinkFootprintWhenIdle(true, false);
        await new Promise(resolve => setTimeout(resolve, 0));
    }
    Atomics.store(state, "isOver", true);
    thread.join();
    assert(state.tier >= requiredTier, "no search was made in the tier");
}

// A collection does not wait for a long search. These do not end.
function testLongSearches()
{
    const subject = "a".repeat(4000000);
    subject.charCodeAt(0);
    for (const [expression, expected] of [["regExp.test(subject)", true], ["subject.search(regExp)", 0], ["/a*a*[bc]/.test(subject)", true]]) {
        const func = define(expression), state = { isWarm: false, hasEnded: false, error: null };
        start(() => {
            const regExps = [RegExp("a*a*[bc]"), RegExp("a*a*[bd]")];
            try {
                shouldReachTier(expression, () => func(regExps[regExps.turn ^= 1], "ab", expected), 100000);
            } catch (error) {
                state.error = error;
            }
            Atomics.store(state, "isWarm", true);
            func(regExps[0], subject, expected);
            Atomics.store(state, "hasEnded", true);
        });
        while (!Atomics.load(state, "isWarm")) { }
        if (state.error)
            throw state.error;
        for (let i = 0; i < 5; ++i) {
            const refs = Array.from({ length: 100 }, () => new WeakRef({ }));
            releaseWeakRefs();
            fullGC();
            assert(refs.some(ref => !ref.deref()), "nothing was collected");
        }
        assert(!$vm.useRegExpJIT() || !Atomics.load(state, "hasEnded"), "the search has ended");
    }
}

testDroppedCode().then(testLongSearches).then(() => quit(), error => {
    print(error, error.stack);
    $vm.abort();
});
