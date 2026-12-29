//@ skip if !$isWasmPlatform
//@ requireOptions("--useSourcePhaseImports=1")
function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value: ${String(actual)}, expected ${String(expected)}`);
}

for (const source of [
    `import source x from "x";`,
    `import source source from "x";`,
    `import source from from "x";`,
    `import source from "x";`,
    `import source, { y } from "x";`,
    `import source x from "x" with { type: "json" };`,
    `import.source("x");`,
    `import.source("x", { });`,
])
    checkModuleSyntax(source);

for (const source of [
    `import source { x } from "x";`,
    `import source * as x from "x";`,
    `import source x, { y } from "x";`,
    `import source x;`,
    `import s\\u006furce x from "x";`,
    `import.source;`,
    `new import.source("x");`,
]) {
    let error;
    try {
        checkModuleSyntax(source);
    } catch (thrown) {
        error = thrown;
    }
    if (!error)
        throw new Error(`no error for ${source}`);
}

const AbstractModuleSource = Object.getPrototypeOf(WebAssembly.Module);
shouldBe(AbstractModuleSource.name, "AbstractModuleSource");
shouldBe(AbstractModuleSource.length, 0);
shouldBe(Object.getPrototypeOf(WebAssembly.Module.prototype), AbstractModuleSource.prototype);
shouldBe(AbstractModuleSource.prototype[Symbol.toStringTag], undefined);

asyncTestStart(1);
(async () => {
    const module = await import.source("./resources/source-phase-imports.wasm");
    shouldBe(module instanceof WebAssembly.Module, true);
    shouldBe(Object.getOwnPropertyDescriptor(AbstractModuleSource.prototype, Symbol.toStringTag).get.call(module), "WebAssembly.Module");
    shouldBe((await import("./resources/source-phase-imports.js")).module, module);
    shouldBe(await import.source("./resources/source-phase-imports.js").catch(error => error instanceof SyntaxError), true);
    asyncTestPassed();
})();

{
    let message;
    $vm.createGlobalObject().eval("import.source('x')").catch(error => { message = error.message; });
    drainMicrotasks();
    if (message !== "Could not import the module 'x'.")
        throw new Error(`bad message: ${message}`);
}
