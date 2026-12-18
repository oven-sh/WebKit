//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Each subject is long enough for its search to let other threads collect. test() and exec() have different machine code.
const narrow = "-".repeat(20000);
const wide = "\u{1F600}".repeat(10000);
const run = "x".repeat(40);
const pairs = "ba".repeat(150000);

const withTable = /^(?:(?:x)+)+y|(c|)z$/u;
// No flat program takes two groups of one name.
const withoutTable = /^(?:(?:x)+)+(?:(?<n>y)|(?<n>w))/;
const outOfStack = /^(?:(a)|bc?)*$/;

const searches = [
    () => shouldBe(withTable.exec(`${run}${narrow}cz`).join(), "cz,c"),
    () => shouldBe(withTable.exec(`${run}${wide}cz`).index, 20040),
    () => shouldBe(`${run}${wide}cz`.search(withTable), 20040),
    () => shouldBe(withTable.test(run + narrow), false),
    () => shouldBe(withoutTable.exec(run + narrow), null),
    () => shouldBe(withoutTable.test(run + narrow), false),
    () => shouldBe(outOfStack.exec(pairs)[1], "a"),
    () => shouldBe(pairs.search(outOfStack), 0),
];

const state = { searching: searches.length };
inParallel(searches.length + 1, index => {
    if (index === searches.length) {
        for (let searching; searching = Atomics.load(state, "searching");) {
            edenGC();
            Atomics.wait(state, "searching", searching, 10);
        }
        return;
    }
    try {
        searches[index]();
    } finally {
        Atomics.sub(state, "searching", 1);
    }
});
