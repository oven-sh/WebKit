//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/lockstep.js", "caller relative");

// The functions of one scope share the list of its variables that may be uninitialized. Each thread compiles other ones.
const sibling = n => `function () {
    let own = ${n};
    const results = [() => () => own + early, () => eval("() => own + early")].map(f => f()());
    shouldThrow(() => { let inner; return (() => [inner, late, ownLate])(); }, ReferenceError);
    shouldThrow(() => eval("ownLate"), ReferenceError);
    let ownLate;
    return results;
}`;
const siblings = round => new Function(`
    let early = ${round};
    return [${Array.from({ length: 8 }, (_, n) => sibling(n))}];
    let late, only${round % 8};`)();
for (const make of [siblings, round => new Thread(siblings, round).join()]) {
    raceOnEach(20, make, (functions, thread, round) => {
        for (let i = 0; i < functions.length; ++i) {
            const n = (i + thread * 2) % functions.length;
            shouldAllBe(functions[n](), n + round);
        }
        if (round % 8 === thread)
            fullGC();
    });
}

// One function is compiled for a call and for construction, and has its text read.
raceOnEach(100, round => eval(`(function named() { return { round: (() => ${round})() }; })`), (f, thread, round) => {
    if (thread === 3)
        assert(String(f).includes(f.name));
    shouldBe((thread & 1 ? new f : f()).round, round);
});

// The same text gives the same bytecode to several functions. The one that was linked first has died.
const text = round => `(function (object) { return object.x + ${round}; })`;
const survivors = Array.from({ length: 50 }, (_, round) => {
    const [first, second] = [0, 1].map(() => (0, eval)(text(round)));
    shouldBe(first({ x: 0 }), second({ x: 0 }));
    return second;
});
fullGC();
inLockstep(4, survivors, (f, thread) => shouldBe(f({ x: thread }), thread + survivors.indexOf(f)));

// A copy that is linked while a lexical binding comes to shadow a property sees the binding afterwards.
const readers = raceOnEach(100, round => {
    globalThis["shadowed" + round] = "property";
    const read = new Function(`try { return [${Array(50).fill("shadowed" + round)}]; } catch { }`);
    read();
    return read;
}, (read, thread, round) => thread ? read() : loadString(`let shadowed${round} = "binding";`));
inParallel(4, () => readers.forEach(([read]) => shouldAllBe(read(), "binding")));
