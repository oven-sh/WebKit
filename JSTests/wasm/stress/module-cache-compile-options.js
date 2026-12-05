//@ requireOptions("--useWasmJSStringBuiltins=true")

// A module that is compiled with options is changed after it is made (Wasm::Module::applyCompileOptions), so it is
// never the Module that another caller with the same bytes gets, and never gets one that is.

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(what + ": expected " + expected + " but got " + actual);
}

function section(id, payload) {
    return [id, payload.length, ...payload];
}

function name(text) {
    return [text.length, ...[...text].map(character => character.charCodeAt(0))];
}

// (import "wasm:js-string" "length" (func (param externref) (result i32)))
// (func (export exportName) (param externref) (result i32) (call 0 (local.get 0)))
function moduleBytes(exportName) {
    return new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
        ...section(1, [1, 0x60, 1, 0x6f, 1, 0x7f]), ...section(2, [1, ...name("wasm:js-string"), ...name("length"), 0, 0]),
        ...section(3, [1, 0]), ...section(7, [1, ...name(exportName), 0, 1]), ...section(10, [1, 6, 0, 0x20, 0, 0x10, 0, 0x0b])]);
}

const options = { builtins: ["js-string"] };
const imports = { "wasm:js-string": { length: string => -1 } };
const share = $vm.wasmModulesShareCode;
const enabled = $vm.wasmModuleSharing().enabled;
// With the builtin, the import is the length of the string. Without, it is the function of the import object.
const run = (module, withBuiltin) => {
    const exports = new WebAssembly.Instance(module, withBuiltin ? { } : imports).exports;
    return exports[Object.keys(exports)[0]]("four");
};

const withOptions = {
    constructor: async bytes => new WebAssembly.Module(bytes, options),
    compile: bytes => WebAssembly.compile(bytes, options),
    instantiate: async bytes => (await WebAssembly.instantiate(bytes, { }, options)).module,
};

async function main() {
    for (const how in withOptions) {
        const bytes = moduleBytes(how);
        const modules = [];
        for (let i = 0; i < 4; ++i)
            modules.push(await withOptions[how](bytes));
        for (let i = 0; i < modules.length; ++i) {
            shouldBe($vm.wasmModuleSharing(modules[i]).sharedSourceSize, 0, how + ": load " + i + " is not in the cache");
            shouldBe(run(modules[i], true), 4, how + ": load " + i + " has the builtin");
            for (let j = 0; j < i; ++j)
                shouldBe(share(modules[i], modules[j]), false, how + ": loads " + i + " and " + j);
        }

        // The same bytes without options, while the modules above are alive, and with options again after that.
        new WebAssembly.Module(bytes);
        const plain = new WebAssembly.Module(bytes);
        shouldBe(share(new WebAssembly.Module(bytes), plain), enabled, how + ": without options");
        shouldBe(run(plain, false), -1, how + ": without options, the import is the import object's");
        const after = await withOptions[how](bytes);
        shouldBe(share(after, plain), false, how + ": with options after a shared module");
        shouldBe(run(after, true), 4, how + ": with options after a shared module, has the builtin");
        shouldBe(run(plain, false), -1, how + ": the shared module is not changed");
        shouldBe(WebAssembly.validate(bytes, options), true, how + ": validate with options");
    }
}

main().catch(function (error) {
    print(String(error));
    print(String(error.stack));
    $vm.abort();
});
