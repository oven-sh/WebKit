//@ runDefault("--useConcurrentJIT=0")
//@ run("dfg", "--useConcurrentJIT=0", "--useFTLJIT=0")
//@ runFTLEagerNoCJITValidate

load("./resources/regexp-time-limit.js", "caller relative");

function inlined(string) { return /a*a*a*a*[bc]/.test(string); }
noInline(inlined);

// The RegExpObject waits for the slow path in a slot that code which is not inlined uses for lookbehinds.
function withLookbehind(string) { return /(?<!x)a*[bc]/.test(string); }
noInline(withLookbehind);

// Over budget on the compiler's thread, which must not fold it to false.
function constant() { return /(?:a+)+b|!/.test("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!"); }
noInline(constant);

for (let i = 0; i < testLoopCount; ++i) {
    if (inlined(i & 1 ? "ab" : "ax") !== !!(i & 1) || withLookbehind(i & 1 ? "ab" : "ax") !== !!(i & 1) || !constant())
        throw new Error(`wrong at ${i}`);
}

// Twice, since the inlined code leaves a rope to the slow path.
for (const [subject, expected] of [["a".repeat(2000) + "!", false], ["a".repeat(2000) + "!b", true]]) {
    if (inlined(subject) !== expected || inlined(subject) !== expected || withLookbehind(subject) !== expected)
        throw new Error(`expected ${expected}`);
}

// It reads all of a long subject once, and must not leave that to the slow path to do again. That would go over budget at the "a"s.
function overBudgetOf(subject) {
    inlined(subject);
    const before = $vm.regExpLinearEngineCounts().overBudget;
    if (!inlined(subject))
        throw new Error("did not match");
    return $vm.regExpLinearEngineCounts().overBudget - before;
}
if (overBudgetOf("aaaaaaaaaa!" + "a".repeat(100000) + "b") > overBudgetOf("aaaaaaaaaa!" + "a".repeat(1000) + "b"))
    throw new Error("took the slow path for the length of the subject");

// It reads little of a long subject, and must not spend the budget of the whole.
const long = "a".repeat(2000) + "!b" + " ".repeat(16000000);
for (let i = 0; i < 500; ++i) {
    if (!inlined(long))
        throw new Error("did not match the long subject");
}
shouldNotHaveTakenMinutes();
