//@ requireOptions("--useJSThreads=1", "--useSourcePhaseImports=1")
load("./resources/harness.js", "caller relative");
load("./resources/source-phase.js", "caller relative");

const sourceImports = [
    loader => shouldReject(loader.importSource("host:a"), NoSourceError),
    loader => shouldReject(loader.importModule("./host-without-source.js"), NoSourceError),
];

async function afterJobs(count, func) {
    while (count--)
        await undefined;
    return func();
}

async function shouldStayLoaded(loader, imported) {
    const namespace = await imported;
    assert(await loader.importModule("host:a") === namespace, "the main thread has another module");
    assert(await onOtherThread(() => loader.importModule("host:a")) === namespace, "a thread has another module");
}

async function doesNotEvaluateOnThread(importSource) {
    const loader = await newLoader();
    const host = newHost();
    await onOtherThread(() => importSource(loader));
    shouldBe(host.evaluations, 0);
    await shouldStayLoaded(loader, loader.importModule("host:a"));
    shouldBe(host.evaluations, 1);
}

async function threadImportsBetweenJobs(importSource) {
    for (let jobs = 0; jobs < 20; ++jobs) {
        const loader = await newLoader();
        newHost();
        const failed = importSource(loader);
        const imported = await afterJobs(jobs, () => onOtherThread(() => loader.importModule("host:a")));
        await failed;
        await shouldStayLoaded(loader, imported);
    }
}

async function threadImportsWhileHostRefuses(importSource) {
    const loader = await newLoader();
    let imported;
    newHost({
        source() {
            imported ??= onOtherThread(() => loader.importModule("host:a"));
            throw new NoSourceError;
        },
    });
    await importSource(loader);
    await shouldStayLoaded(loader, imported);
}

async function failsWhileThreadEvaluates(importSource) {
    const loader = await newLoader();
    const started = new Latch, failed = new Latch;
    newHost({
        evaluate() {
            started.open();
            failed.wait();
        },
    });
    const thread = new Thread(() => loader.importModule("host:a"));
    started.wait();
    await importSource(loader).finally(() => failed.open());
    await shouldStayLoaded(loader, thread.join());
}

async function fetchEndsOnThread(importSource) {
    const loader = await newLoader();
    const started = Promise.withResolvers(), fetched = Promise.withResolvers();
    const host = newHost({
        fetch() {
            started.resolve();
            return fetched.promise;
        },
    });
    const failed = importSource(loader);
    await started.promise;
    onOtherThread(fetched.resolve);
    await failed;
    shouldBe(host.evaluations, 0);
}

async function threadRemovesEntry() {
    for (let jobs = 0; jobs < 4; ++jobs) {
        const loader = await newLoader();
        const source = { };
        const host = newHost({
            fetch(removeEntry) { this.removeEntry = removeEntry; },
            source: () => source,
        });
        const first = loader.importSource("host:source/a");
        const second = afterJobs(jobs, () => {
            const imported = loader.importSource("host:source/a");
            onOtherThread(host.removeEntry);
            return imported;
        });
        shouldBe(await first, source);
        shouldBe(await second, source);
    }
}

async function race(importSource) {
    for (let round = 0; round < 20; ++round) {
        const loader = await newLoader();
        newHost();
        const threads = new Thread(() => inParallel(4, index => index & 1 ? importSource(loader) : loader.importModule("host:a")));
        await importSource(loader);
        const results = await Promise.all(await threads.asyncJoin());
        await shouldStayLoaded(loader, results[0]);
        await shouldStayLoaded(loader, results[2]);
    }
}

asyncTest(async () => {
    for (const importSource of sourceImports) {
        await doesNotEvaluateOnThread(importSource);
        await threadImportsBetweenJobs(importSource);
        await threadImportsWhileHostRefuses(importSource);
        await failsWhileThreadEvaluates(importSource);
        await fetchEndsOnThread(importSource);
        await race(importSource);
    }
    await threadRemovesEntry();
});
