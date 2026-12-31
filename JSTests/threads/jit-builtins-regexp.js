//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// Each thread has its own last match, whichever way it was made and whoever made the RegExp.
{
    const constant = /(\d)x/, simple = /\dx/, sticky = /.(\d)/y;
    const others = [/(\d)x/, new Thread(() => new RegExp("(\\d)x+")).join()];
    const subjects = ["a0x", "a1x", "a2x"];
    const step = (i, thread) => {
        const subject = subjects[thread];
        const check = () => {
            shouldBe(RegExp.input, subject);
            assert(/^folded$/.test("folded"));
            shouldBe(RegExp.lastMatch, "folded");
        };
        check(assert(constant.test(subject)));
        check(assert(simple.test(subject)));
        check(assert(others[i & 1].test(subject)));
        check(shouldBe(subject.search(others[i & 1]), 1));
        check(shouldBe(+constant.exec(subject)[1], thread));
        check(shouldBe(+subject.match(/\d/g)[0], thread));
        sticky.lastIndex = 0;
        check(shouldBe(+sticky.exec(subject)[1], thread));
        return currentTier() >= requiredTier;
    };
    raceOptimized(5000, step, step, step);
}

// And in each realm.
{
    const realm = createGlobalObject();
    const testThere = realm.eval("subject => /b/.test(subject)");
    runOptimized((i, thread) => {
        assert(testThere("b" + thread) && /a/.test("a" + thread));
        shouldBe(realm.RegExp.input, "b" + thread);
        shouldBe(RegExp.input, "a" + thread);
        return currentTier() >= requiredTier;
    });
}

// A thread reads the lastIndex that it has stored, also if optimized code has made the RegExp.
{
    const box = { regExp: /\w/g };
    const step = (i, thread) => {
        if (!(i & 63))
            box.regExp = /\w/g;
        const { regExp } = box;
        regExp.lastIndex = thread;
        for (let index = thread; index < 6; ++index) {
            shouldBe(regExp.lastIndex, index);
            assert(index & 1 ? regExp.test("abcdef") : regExp.exec("abcdef").index === index);
        }
        assert(!regExp.test("abcdef"));
        shouldBe(regExp.lastIndex, 0);
        return currentTier() >= requiredTier;
    };
    raceOptimized(10000, step, step, step);
}

// More of them than the table of recent ones has room for, and values that are no numbers.
{
    const regExps = Array.from({ length: 600 }, (_, i) => i & 1 ? /a/g : /a/);
    const step = (i, thread) => {
        const value = i & 3 ? thread : { thread };
        for (const regExp of regExps)
            regExp.lastIndex = value;
        for (const regExp of regExps)
            shouldBe(regExp.lastIndex, value);
        return currentTier() >= requiredTier;
    };
    raceOptimized(20, step, step, step);
}

// No store lands once lastIndex is read-only.
{
    const box = { regExp: /a/g };
    const store = i => {
        const optimized = currentTier() >= requiredTier;
        box.regExp.lastIndex = i;
        return optimized;
    };
    raceOptimized(2000, store, store, i => {
        const optimized = currentTier() >= requiredTier;
        if (!(i & 255)) {
            const { regExp } = box;
            const value = Object.freeze(regExp).lastIndex;
            box.regExp = i & 256 ? /a/g : /a/;
            for (let j = 0; j < 100; ++j)
                shouldBe(Reflect.get(regExp, "lastIndex"), value);
        }
        return optimized;
    });
}

// A match can run JavaScript that another thread has put in lastIndex behind the check.
{
    const regExp = /a/y;
    const local = new ThreadLocal;
    const hook = { valueOf() { local.value[0] = { }; return 0; } };
    const step = () => {
        const optimized = currentTier() >= requiredTier;
        const array = local.value = [1.5];
        Atomics.load(hook, "valueOf");
        array[0] = 2.5;
        regExp.exec("a");
        "a".replace(regExp, "b");
        assert(array[0] === 2.5 || typeof array[0] === "object");
        return optimized;
    };
    raceOptimized(5000, step, step, i => {
        regExp.lastIndex = i & 1023 ? 0 : hook;
        return currentTier() >= requiredTier;
    });
}

{
    const restricted = new Thread(() => Thread.restrict(/a/g)).join();
    const read = regExp => (regExp.lastIndex === -1) || currentTier() >= requiredTier;
    const write = regExp => (regExp.lastIndex = 0, currentTier() >= requiredTier);
    for (const access of [read, write]) {
        noInline(access);
        raceOptimized(10, () => access(/a/g));
        shouldThrow(() => access(restricted), ConcurrentAccessError);
    }
}

// Nor does it take one to call what finds nothing on the RegExp itself.
for (const flags of ["", "g"]) {
    const restricted = new Thread(() => Thread.restrict(new RegExp("a", flags))).join();
    const flagsOf = Object.getOwnPropertyDescriptor(RegExp.prototype, "flags").get;
    for (const call of ["RegExp.prototype.exec.call(regExp, 'a')", "RegExp.prototype.test.call(regExp, 'a')", "RegExp.prototype[Symbol.search].call(regExp, 'a')", "flagsOf.call(regExp)"]) {
        const access = new Function("flagsOf", `return regExp => { ${call}; return currentTier() >= requiredTier; } // ${flags}`)(flagsOf);
        noInline(access);
        raceOptimized(10, () => access(new RegExp("a", flags)));
        shouldThrow(() => access(restricted), ConcurrentAccessError);
    }
}

// A literal that is also kept somewhere is the one that is searched with.
{
    runOptimized(() => {
        let kept;
        shouldBe("aba".replace(/a/g, "c") + "aba".match(/a/g).length + RegExp.leftContext, "cbc2ab");
        shouldBe("aba".replace(kept = /a/g, (kept.lastIndex = 2, "c")), "cbc");
        shouldBe(kept.lastIndex, 0);
        return currentTier() >= requiredTier;
    });
}

// Threads go through texts of their own with one RegExp, by test() alone.
for (const source of ["/[a-z]+ /y", "/[a-z]+ /g"]) {
    const texts = [["a ", 20], ["bb ", 20], ["ccc ", 5000]].map(([word, count]) => Array(count).fill(word).join(""));
    const scan = new Function("regExp", "texts", `return (i, thread) => {
        const text = texts[thread], step = thread + 2;
        let position = regExp.lastIndex = i & 1 ? 0 : text.length - 10 * step;
        for (let left = 30; left-- && position < text.length; position += step)
            assert(regExp.test(text) && regExp.lastIndex === position + step && RegExp.lastMatch.length === step);
        assert(position < text.length || (!regExp.test(text) && regExp.lastIndex === 0));
        return currentTier() >= requiredTier;
    } // ${source}`)(eval(source), texts);
    raceOptimized(2000, scan, scan, scan);
}

// A lastIndex that threads contend for, that one of them then has to itself, and so on. A new thread sees the last store.
{
    const regExp = /a/g, text = "ba".repeat(50);
    const search = (i, thread) => {
        const start = (i + thread) % 50 * 2;
        regExp.lastIndex = start;
        assert(regExp.test(text));
        shouldBe(regExp.lastIndex, start + 2);
        return currentTier() >= requiredTier;
    };
    const readElsewhere = () => new Thread(() => regExp.lastIndex).join();
    for (let round = 0; round < 4; ++round) {
        raceOptimized(5000, search, search, search);
        new Thread(() => { regExp.lastIndex = 1000; }).join();
        shouldBe(readElsewhere(), 1000);
        for (let i = 0; i <= 10000; ++i)
            regExp.lastIndex = i;
        shouldBe(readElsewhere(), 10000);
        if (round & 1)
            edenGC();
        shouldBe(readElsewhere(), 10000);
    }
}
