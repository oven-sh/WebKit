//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useConcurrentJIT=0")
load("./resources/harness.js", "caller relative");

// The description of a symbol is another key than the symbol.

function testMegamorphicSites() {
    const get = (o, k) => o[k], put = (o, k, v) => o[k] = v, has = (o, k) => k in o;
    [get, put, has].forEach(site => noInline(site));
    const a = Symbol.for("aa"), b = Symbol.for("bb"), c = Symbol.for("cc"), o = { [a]: "symbol's", [b]: "symbol's", [c]: "symbol's" };
    for (let i = 0; i < 20; ++i)
        o["k" + i] = i;
    const keys = Reflect.ownKeys(o);
    for (let i = 0; i < testLoopCount; ++i) {
        const key = keys[i % keys.length];
        put(o, key, get(o, key));
        has(o, key);
    }
    shouldBe(get(o, a.description), undefined);
    shouldBe(has(o, Symbol.keyFor(b)), false);
    put(o, c.description, "string's");
    shouldBe(`${o[c]} ${o.cc}`, "symbol's string's");
}

function testAtomics() {
    const add = (o, k) => Atomics.add(o, k, 1);
    noInline(add);
    const symbol = Symbol.for("hits"), o = { [symbol]: 100, hits: 0, other: 0 };
    for (let i = 0; i < testLoopCount; ++i)
        add(o, "other");
    Atomics.add(o, symbol, 0);
    add(o, symbol.description);
    shouldBe(`${o[symbol]} ${o.hits}`, "100 1");
}

function testOtherWidth(name) {
    const get = (o, k) => o[k];
    noInline(get);
    const symbol = Symbol.for($vm.make16BitStringIfPossible(name)), o = { [symbol]: "symbol's", [name]: "string's" };
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(get(o, symbol.description), "string's");
    shouldBe(get(o, symbol), "symbol's");
}

testMegamorphicSites();
testAtomics();
testOtherWidth("secret");
testOtherWidth("too long to become an 8-bit copy");

for (const [symbol, text] of [[Symbol.iterator, "Symbol.iterator"], [Symbol.for(""), ""], [Symbol.for("a"), "a"], [Symbol.for("long".repeat(100)), "long".repeat(100)], [Symbol(), undefined]])
    shouldBe(symbol.description, text);

// These strings are made from private names, which an assertion checks.
const makeMethod = $vm.createBuiltin("(function () { return { @iteratedObject() { } }.@iteratedObject; })");
shouldBe(makeMethod().bind().name, "bound " + makeMethod().name);
$vm.getStructureTransitionList({ [Symbol("name")]: 1 });
