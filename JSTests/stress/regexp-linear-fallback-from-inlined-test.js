//@ runDefault("--useConcurrentJIT=0")
//@ run("dfg", "--useConcurrentJIT=0", "--useFTLJIT=0")
//@ runFTLEagerNoCJITValidate

function inlined(string) { return /a*a*a*a*[bc]/.test(string); }
noInline(inlined);

// Over budget on the compiler's thread, which must not fold it to false.
function constant() { return /(?:a+)+b|!/.test("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!"); }
noInline(constant);

for (let i = 0; i < testLoopCount; ++i) {
    if (inlined(i & 1 ? "ab" : "ax") !== !!(i & 1) || !constant())
        throw new Error(`wrong at ${i}`);
}

// Twice, since the inlined code leaves a rope to the slow path.
for (const [subject, expected] of [["a".repeat(2000) + "!", false], ["a".repeat(2000) + "!b", true]]) {
    if (inlined(subject) !== expected || inlined(subject) !== expected)
        throw new Error(`expected ${expected}`);
}
