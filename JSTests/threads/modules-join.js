//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Each name has its own instances of the modules.
const loaders = Object.fromEntries(["started", "started-later", "older", "terminated"].map(name => [name, $vm.createModuleLoader()]));
const importBody = name => $vm.moduleLoaderImport(loaders[name], "./resources/modules/body.js");
const importAsyncBody = name => $vm.moduleLoaderImport(loaders[name], "./resources/modules/async-body.js");

async function importUnfinished(load, name) {
    const namespace = await load(name);
    shouldThrow(() => namespace.value, ReferenceError);
    return namespace.early;
}

asyncTest(async () => {
    // A thread does not wait for the module that has started it.
    globalThis.body = () => new Thread(importUnfinished, importBody, "started").join();
    shouldBe(await (await importBody("started")).value, 1);

    globalThis.asyncBody = () => new Thread(importUnfinished, importAsyncBody, "started").asyncJoin();
    shouldBe((await importAsyncBody("started")).value, 1);

    globalThis.asyncBody = async () => {
        await 0;
        return new Thread(importUnfinished, importAsyncBody, "started-later").join();
    };
    shouldBe((await importAsyncBody("started-later")).value, 1);

    // Nor for one that joins it.
    {
        const isInBody = new Latch;
        const thread = new Thread(() => {
            isInBody.wait();
            return importUnfinished(importBody, "older");
        });
        globalThis.body = () => {
            isInBody.open();
            return thread.join();
        };
        shouldBe(await (await importBody("older")).value, 1);
    }

    // A top-level await ends on another thread while its importer is on the stack of this one.
    {
        const isInBody = new Latch;
        const mayEnd = new Latch;
        globalThis.asyncBody = async () => {
            isInBody.open();
            await Atomics.waitAsync(mayEnd, "isOpen", false).value;
            return 1;
        };
        const thread = new Thread(() => import("./resources/modules/async-body.js"));
        globalThis.body = () => {
            mayEnd.open();
            thread.join();
            return 2;
        };
        isInBody.wait();
        shouldBe((await import("./resources/modules/importer.js")).value, 3);
    }

    // A thread that waits for a module can be terminated.
    {
        const isInBody = new Latch;
        const isImporting = new Latch;
        const thread = new Thread(() => {
            isInBody.wait();
            importBody("terminated");
            isImporting.open();
        });
        globalThis.body = () => {
            isInBody.open();
            isImporting.wait();
            $vm.terminateThreads();
            return shouldThrow(() => thread.join(), Error).message;
        };
        shouldBe((await importBody("terminated")).value, "Thread was terminated");
    }
});
