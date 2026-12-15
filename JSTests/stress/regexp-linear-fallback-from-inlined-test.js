//@ requireOptions("--maximumRegExpTestInlineCodesize=2000")
//@ runDefault("--useConcurrentJIT=0")
//@ run("dfg", "--useConcurrentJIT=0", "--useFTLJIT=0")
//@ run("every-step", "--useConcurrentJIT=0", "--regExpStepsPerSliceForTesting=1", "--regExpLinearEngineTimeShare=0.25", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runFTLEagerNoCJITValidate

load("./resources/regexp-time-limit.js", "caller relative");

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

function inlined(string) { return /a*a*a*a*[bc]/.test(string); }
noInline(inlined);

function withLookbehind(string) { return /(?<!x)a*[bc]/.test(string); }
noInline(withLookbehind);

// The FTL keeps these in registers, which a poll has to leave as they are.
const names = Array.from({ length: 24 }, (_, i) => i);
const amongLiveValues = new Function("string", "integers", "doubles", `
    ${names.map(i => `const i${i} = integers[${i}], d${i} = doubles[${i}];`).join("\n")}
    integers[string.length & 7] |= 0;
    doubles[string.length & 7] += 0;
    const sign = /a*a*a*[bd]/.test(string) ? 1 : -1;
    return ${names.map(i => `(i${i} * sign + d${i} * sign)`).join(" + ")};`);
noInline(amongLiveValues);
const integers = Int32Array.from(names, i => 1 << i), doubles = Float64Array.from(names, i => 2 ** -(i + 1));
const sum = 2 ** 24 - 2 ** -24;

// The compiler's thread must not fold it to false.
function constant() { return /(?:a+)+b|!/.test("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!"); }
noInline(constant);

for (let i = 0; i < testLoopCount; ++i) {
    const matches = !!(i & 1), subject = matches ? "axb" : "ax";
    shouldBe(inlined(subject), matches);
    shouldBe(withLookbehind(matches ? "a-b" : subject), matches);
    shouldBe(amongLiveValues(subject, integers, doubles), matches ? sum : -sum);
    shouldBe(constant(), true);
}

// Backtracking polls and goes on to its own answer in the shorter ones, and is cut short in the longer ones.
for (const length of [12, 30, 2000]) {
    for (const matches of [false, true]) {
        const front = "a".repeat(length) + "!", subject = front + (matches ? "aab-" : "");
        // The inlined code leaves a rope to the slow path.
        /./.exec(subject);
        const before = $vm.regExpLinearEngineCounts().overBudget;
        shouldBe(inlined(subject), matches);
        // It does not start over.
        if (length < 2000)
            shouldBe($vm.regExpLinearEngineCounts().overBudget - before <= 1, true);
        if (matches) {
            shouldBe(RegExp.leftContext, front);
            shouldBe(RegExp.rightContext, "-");
        }
        shouldBe(withLookbehind(subject), matches);
        shouldBe(amongLiveValues(subject, integers, doubles), matches ? sum : -sum);
    }
}

// It reads little of a long subject, and must not take the time of the whole.
const long = "a".repeat(2000) + "!b" + " ".repeat(16000000);
for (let i = 0; i < 500; ++i)
    shouldBe(inlined(long), true);
shouldNotHaveTakenMinutes();
