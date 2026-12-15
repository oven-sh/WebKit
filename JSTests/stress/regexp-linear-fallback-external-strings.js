//@ requireOptions("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1")
//@ runDefault
//@ run("forced", "--forceRegExpLinearEngine=1")

// The fallback can have the last reference to a string. These crash if they are freed where their embedder could run JavaScript, such as inside a match.

load("./resources/regexp-linear-counts.js", "caller relative");

const external = length => $vm.createExternalString("a".repeat(length));

function abandonSearch() {
    shouldBeAnswered("search", scale => external(50000 * scale).matchAll(/a*b|a/g).take(2000).toArray(), () => 100);
}

function attack() {
    shouldBeAnswered("match", () => /(a+)+[bc]/.exec(external(100).slice(1)));
}

for (let i = 0; i < 10; ++i) {
    for (const action of [abandonSearch, attack]) {
        action();
        /x/.exec("x");
        for (let collections = i % 4; collections--;)
            gc();
    }
}
