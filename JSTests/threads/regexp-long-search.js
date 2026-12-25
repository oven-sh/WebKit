//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=5")
load("./resources/harness.js", "caller relative");

// Subjects that only the searching thread refers to survive the collections that the others make meanwhile.
{
    const regExp = /(\d+)(?:!|\?)/gu;
    // Its machine code runs out of stack, and the interpreter takes over.
    const deep = /^(?:(a)|bc?)*$/;
    const state = { searching: 3 };
    inParallel(4, index => {
        if (!index) {
            while (Atomics.load(state, "searching"))
                edenGC();
            return;
        }
        try {
            const gap = ["-", "あ", "\u{1F600}"][index - 1].repeat(20000);
            for (let i = 0; i < 10; ++i) {
                const subject = () => `x${gap}${index}!${gap}${i}?${gap}`.slice(1);
                shouldBe(subject().search(regExp), gap.length);
                shouldBe(subject().match(regExp).join(), `${index}!,${i}?`);
                shouldBe(subject().split(regExp)[3], `${i}`);
                shouldBe(subject().replace(regExp, "$1"), `${gap}${index}${gap}${i}${gap}`);
                shouldBe(Array.from(subject().matchAll(regExp), match => match[1]).join(), `${index},${i}`);
                shouldBe(RegExp.$1, `${i}`);
            }
            shouldBe(index & 1 ? deep.test("ba".repeat(150000)) : deep.exec("ba".repeat(150000))[1] === "a", true);
        } finally {
            Atomics.sub(state, "searching", 1);
        }
    });
}

// Every match goes to exactly one of the threads that share an iterator, even an empty one.
for (const regExp of [/b/g, /(?=b)/g]) {
    const iterator = `${"a".repeat(40)}b`.repeat(1000).matchAll(regExp);
    const indices = inParallel(4, () => Array.from(iterator, match => match.index)).flat();
    shouldBe(indices.length, 1000);
    shouldBe(new Set(indices).size, 1000);
}

// While threads are in searches that do not end, another matches with the same RegExp and collects.
{
    const regExp = /(a*)a*a*[bc]\1/g;
    const subject = "a".repeat(100000);
    const searches = [() => subject.search(regExp), () => subject.replace(regExp, "-"), () => subject.matchAll(regExp).next()];
    // These go on in the interpreter once the machine code has run out of stack.
    const deep = /^(?:(x)|yz?)*!|(?!a+$)a/;
    const deepSubject = "yx".repeat(150000) + subject.repeat(40);
    searches.push(() => deep.exec(deepSubject), () => deepSubject.search(deep));
    const state = { started: 0 };
    for (const search of searches) {
        new Thread(() => {
            Atomics.add(state, "started", 1);
            for (;;)
                search();
        });
    }
    while (Atomics.load(state, "started") < searches.length) { }

    for (let i = 0; i < 5; ++i) {
        shouldBe("-aba".search(regExp), 1);
        const refs = Array.from({ length: 100 }, () => new WeakRef({ }));
        releaseWeakRefs();
        fullGC();
        assert(refs.some(ref => !ref.deref()), "nothing was collected");
    }
    quit();
}
