//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const runs = { "leaf": 0, "cycle-a": 0, "cycle-b": 0, "body": 0 };
function didRun(name) {
    Atomics.add(runs, name, 1);
}

asyncTest(async () => {
    // This load cannot go on before the threads have been joined.
    const pending = import("./resources/modules/cycle-a.js");
    const declared = await Promise.all(inParallel(4, async index => {
        const namespace = await import(`./resources/modules/cycle-${"ab"[index & 1]}.js`);
        shouldBe(namespace.both(), "ab");
        return namespace.declared;
    }));
    for (const each of declared)
        shouldBe(each, (await pending).declared);
    shouldBe(Object.values(runs).join(), "1,1,1,0");

    for (let round = 0; round < 40; ++round) {
        const loader = $vm.createModuleLoader();
        const outcome = { };
        globalThis.body = globalThis.asyncBody = () => {
            didRun("body");
            if (round & 1)
                throw outcome;
            return outcome;
        };
        const load = async () => {
            const thread = Thread.current;
            const value = await $vm.moduleLoaderImport(loader, `./resources/modules/${round & 2 ? "async-" : ""}body.js`).then(namespace => namespace.value, error => error);
            shouldBe(Thread.current, thread);
            shouldBe(value, outcome);
        };
        const threads = new Thread(() => inParallel(3, load));
        await load();
        await Promise.all(await threads.asyncJoin());
        shouldBe(runs.body, round + 1);

        // The first read of a function declaration makes the function.
        const leaf = await $vm.moduleLoaderImport(loader, "./resources/modules/leaf.js");
        const { reassign } = leaf;
        inParallel(2, index => index ? reassign(outcome) : leaf.reassigned);
        shouldBe(leaf.reassigned, outcome);
    }
});
