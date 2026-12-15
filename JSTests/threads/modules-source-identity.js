//@ requireOptions("--useJSThreads=1", "--useSourcePhaseImports=1")
load("./resources/harness.js", "caller relative");
load("./resources/source-phase.js", "caller relative");

asyncTest(async () => {
    const ways = [
        loader => loader.importSource("host:source/a"),
        async loader => {
            const { module, own } = await loader.importModule("./host-source.js");
            shouldBe(module, own);
            return module;
        },
    ];

    // Another thread gets the source while the host is making one.
    for (const way of ways) {
        const loader = await newLoader();
        let other;
        newHost({
            source() {
                this.source = () => ({ });
                other = onOtherThread(() => ways[0](loader));
                return { };
            },
        });
        const source = await way(loader);
        shouldBe(source, await other);
        for (const again of ways)
            shouldBe(await again(loader), source);
    }

    newHost({ source: () => ({ }) });
    for (let round = 0; round < 40; ++round) {
        const loader = await newLoader();
        const threads = new Thread(() => inParallel(4, index => ways[index & 1](loader)));
        const source = await ways[round & 1](loader);
        for (const each of await threads.asyncJoin())
            shouldBe(await each, source);
    }
});
