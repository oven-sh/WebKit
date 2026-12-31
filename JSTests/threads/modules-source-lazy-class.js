//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--useSourcePhaseImports=1", "--validateCellLocks=2")
load("./resources/harness.js", "caller relative");

for (let round = 0; round < 20; ++round) {
    const realm = createGlobalObject();
    const { AbstractModuleSource } = realm.$;
    inParallel(4, index => {
        AbstractModuleSource[`p${index}`] = AbstractModuleSource.prototype[`p${index}`] = index;
        const { Module } = realm.WebAssembly;
        shouldBe(Object.getPrototypeOf(Module), AbstractModuleSource);
        shouldBe(Object.getPrototypeOf(Module.prototype).constructor, AbstractModuleSource);
        shouldBe(Module[`p${index}`], index);
        shouldBe(Module.prototype[`p${index}`], index);
    });
}
