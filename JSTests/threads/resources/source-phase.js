// Gives importSource() and importModule() of an empty registry.
function newLoader() {
    return $vm.moduleLoaderImport($vm.createModuleLoader(), "./modules/phases.js");
}

// The calling thread runs no jobs meanwhile.
function onOtherThread(func) {
    return new Thread(func).join();
}

var NoSourceError = class extends Error { };

// See isModuleOfTestHost() in jsc.cpp.
function newHost(overrides) {
    return globalThis.moduleHost = {
        evaluations: 0,
        fetch() { },
        evaluate() { return Atomics.add(this, "evaluations", 1); },
        source() { throw new NoSourceError; },
        ...overrides,
    };
}
