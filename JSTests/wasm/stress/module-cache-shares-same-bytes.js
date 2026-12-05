// The same bytes give the same Wasm::Module while one is alive, in any realm or agent of the process. Bytes the
// process sees for the first time are compiled as before and nothing of them is kept; from the second time on the
// Module can tell its own bytes, and the next caller with the same bytes gets it. Each block has bytes of its own:
// the cache is the process's.

// Not in a mode without the JIT tiers whose code is what a shared Module saves.
const enabled = $vm.wasmModuleSharing().enabled;

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(what + ": expected " + expected + " but got " + actual);
}

function encodeULEB(value) {
    const result = [];
    do {
        let byte = value & 0x7f;
        value >>>= 7;
        if (value)
            byte |= 0x80;
        result.push(byte);
    } while (value);
    return result;
}

function section(id, payload) {
    return [id, ...encodeULEB(payload.length), ...payload];
}

function name(text) {
    return [text.length, ...[...text].map(character => character.charCodeAt(0))];
}

// (func (export exportName) (result i32) (i32.const result)), and a custom section behind the code.
function moduleBytes(exportName, result = 7, trailer = "") {
    return new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
        ...section(1, [1, 0x60, 0, 1, 0x7f]), ...section(3, [1, 0]), ...section(7, [1, ...name(exportName), 0, 0]),
        ...section(10, [1, 4, 0, 0x41, result, 0x0b]), ...section(0, [...name("trailer"), ...name(trailer).slice(1)])]);
}

function run(module) {
    const exports = new WebAssembly.Instance(module).exports;
    return exports[Object.keys(exports)[0]]();
}

const share = $vm.wasmModulesShareCode;

const loaders = {
    constructor: async bytes => new WebAssembly.Module(bytes),
    compile: bytes => WebAssembly.compile(bytes),
    instantiate: async bytes => (await WebAssembly.instantiate(bytes)).module,
    streaming: bytes => $vm.createWasmStreamingCompilerForCompile(compiler => compiler.addBytes(bytes)),
    streamingByteByByte: bytes => $vm.createWasmStreamingCompilerForCompile(compiler => {
        for (const byte of bytes)
            compiler.addBytes(new Uint8Array([byte]));
    }),
    otherRealm: async bytes => new (createGlobalObject().WebAssembly.Module)(bytes),
};

async function main() {
    // Each way to compile: the first time is not shared, the third is the second.
    for (const how in loaders) {
        const bytes = moduleBytes(how);
        const first = await loaders[how](bytes);
        const second = await loaders[how](bytes);
        const third = await loaders[how](bytes);
        shouldBe(share(first, second), false, how + ": first and second");
        shouldBe(share(third, second), enabled, how + ": third and second");
        shouldBe($vm.wasmModuleSharing(first).sharedSourceSize, 0, how + ": the first is not in the cache");
        shouldBe($vm.wasmModuleSharing(second).sharedSourceSize, enabled ? bytes.length : 0, how + ": the second is");
        shouldBe(third === second, false, how + ": the objects");
        shouldBe(run(first) + run(second) + run(third), 21, how + ": results");
    }

    // Each way to compile finds what another one made.
    {
        const bytes = moduleBytes("found by all");
        new WebAssembly.Module(bytes);
        const shared = new WebAssembly.Module(bytes);
        for (const how in loaders)
            shouldBe(share(await loaders[how](bytes), shared), enabled, how + ": finds the constructor's module");
    }

    // A module without a code section has its key only when the stream ends.
    {
        const empty = new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...section(0, name("no code"))]);
        for (const how of ["streaming", "streamingByteByByte"]) {
            await loaders[how](empty);
            const second = await loaders[how](empty);
            shouldBe(share(await loaders[how](empty), second), enabled, how + ": without code");
        }
    }

    // Bytes that differ, with the same sections before the code and a code section of the same size.
    {
        const variants = [moduleBytes("variant", 7), moduleBytes("variant", 9), moduleBytes("variant", 7, "x"), moduleBytes("variant", 7, "y")];
        const modules = variants.map(bytes => [new WebAssembly.Module(bytes), new WebAssembly.Module(bytes)][1]);
        shouldBe(modules.map(run).join(), "7,9,7,7", "variants");
        for (let i = 0; i < variants.length; ++i) {
            const again = new WebAssembly.Module(variants[i]);
            for (let j = 0; j < variants.length; ++j)
                shouldBe(share(again, modules[j]), enabled && i === j, "variant " + i + " and " + j);
        }
    }

    // More modules of one key than the cache keeps for a key: the ones over the limit are compiled each time, from
    // their own bytes, and keep nothing of them.
    {
        const modules = [];
        for (let i = 0; i < 20; ++i) {
            const bytes = moduleBytes("many of one key", i);
            new WebAssembly.Module(bytes);
            modules.push(new WebAssembly.Module(bytes));
        }
        for (let i = 0; i < 20; ++i) {
            const again = new WebAssembly.Module(moduleBytes("many of one key", i));
            shouldBe(run(again), i, "one key, module " + i);
            shouldBe(share(again, modules[i]), enabled && i < 8, "one key, module " + i + " is shared");
            shouldBe($vm.wasmModuleSharing(modules[i]).sharedSourceSize > 0, enabled && i < 8, "one key, module " + i + " is in the cache");
        }
        shouldBe(modules.map(run).join(), Array.from({ length: 20 }, (_, i) => i).join(), "one key");
    }

    // Two modules that are loaded in turn, and each dropped before the next load, are both shared from their second
    // load on.
    {
        const a = moduleBytes("in turn a"), b = moduleBytes("in turn b");
        const sizes = [];
        for (let i = 0; i < 3; ++i) {
            sizes.push($vm.wasmModuleSharing(new WebAssembly.Module(a)).sharedSourceSize > 0);
            sizes.push($vm.wasmModuleSharing(new WebAssembly.Module(b)).sharedSourceSize > 0);
        }
        shouldBe(sizes.join(), [false, false, enabled, enabled, enabled, enabled].join(), "in turn");
    }

    // What a shared Module keeps of its bytes does not include the function bodies, and a body that differs makes
    // another module.
    if (enabled) {
        const functionCount = 64;
        const body = result => [0, ...Array(100).fill([0x41, 0, 0x1a]).flat(), 0x41, result, 0x0b];
        const bodiesBytes = changed => new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
            ...section(1, [1, 0x60, 0, 1, 0x7f]), ...section(3, [functionCount, ...Array(functionCount).fill(0)]), ...section(7, [1, ...name("bodies"), 0, 0]),
            ...section(10, [functionCount, ...Array.from({ length: functionCount }, (_, i) => [...encodeULEB(body(7).length), ...body(i === changed ? 9 : 7)]).flat()]),
            ...section(0, name("behind the code"))]);
        const bytes = bodiesBytes(-1);
        new WebAssembly.Module(bytes);
        const second = new WebAssembly.Module(bytes);
        shouldBe(share(new WebAssembly.Module(bytes), second), true, "bodies: shared");
        shouldBe($vm.wasmModuleSharing(second).sharedSourceSize, bytes.length, "bodies: size");
        shouldBe($vm.wasmModuleSharing(second).sharedSourceSizeKept, bytes.length - functionCount * body(7).length, "bodies: kept");
        for (const index of [0, 31, 63]) {
            const changed = new WebAssembly.Module(bodiesBytes(index));
            shouldBe(share(changed, second), false, "bodies: function " + index + " differs");
            shouldBe(new WebAssembly.Instance(changed).exports.bodies(), index ? 7 : 9, "bodies: result with function " + index + " changed");
        }
        shouldBe(share(new WebAssembly.Module(bytes), second), true, "bodies: still shared");
    }

    // A buffer that changed since it was compiled.
    {
        const bytes = moduleBytes("changed", 7);
        new WebAssembly.Module(bytes);
        const before = new WebAssembly.Module(bytes);
        bytes[bytes.lastIndexOf(0x41) + 1] = 9;
        const after = new WebAssembly.Module(bytes);
        shouldBe(share(after, before), false, "changed buffer");
        shouldBe(run(before) * 10 + run(after), 79, "changed buffer results");
    }

    // WebAssembly.validate finds a module and does not count as a time the bytes were compiled.
    {
        const bytes = moduleBytes("validated");
        for (let i = 0; i < 3; ++i)
            shouldBe(WebAssembly.validate(bytes), true, "validate");
        const first = new WebAssembly.Module(bytes);
        const second = new WebAssembly.Module(bytes);
        shouldBe(share(first, second), false, "validate is not a sighting");
        shouldBe(WebAssembly.validate(bytes), true, "validate of a shared module");
    }

    // Two compiles of the same bytes that are in flight together end as one Module.
    {
        const bytes = moduleBytes("racing");
        await WebAssembly.compile(bytes);
        const [a, b] = await Promise.all([WebAssembly.compile(bytes), WebAssembly.compile(bytes)]);
        shouldBe(share(a, b), enabled, "racing compiles");
    }

    // Bytes that do not compile are not remembered as a module.
    {
        const invalid = moduleBytes("invalid");
        invalid[invalid.lastIndexOf(0x41)] = 0xff;
        for (let i = 0; i < 3; ++i) {
            let error;
            try {
                new WebAssembly.Module(invalid);
            } catch (e) {
                error = e;
            }
            shouldBe(error instanceof WebAssembly.CompileError, true, "invalid module " + i);
        }
    }

    // An agent gets the Module of this thread, and this thread the Module of an agent.
    {
        const bytes = moduleBytes("agent");
        new WebAssembly.Module(bytes);
        const shared = new WebAssembly.Module(bytes);
        $262.agent.start(`
            $262.agent.receiveBroadcast(buffer => {
                const bytes = new Uint8Array(buffer).slice();
                $262.agent.report(String($vm.wasmModulesShareCode(new WebAssembly.Module(bytes), new WebAssembly.Module(bytes))));
                $262.agent.leaving();
            });
        `);
        const buffer = new SharedArrayBuffer(bytes.length);
        new Uint8Array(buffer).set(bytes);
        $262.agent.broadcast(buffer);
        let report;
        while ((report = $262.agent.getReport()) === null)
            $262.agent.sleep(1);
        shouldBe(report, String(enabled), "agent");
        shouldBe(share(new WebAssembly.Module(bytes), shared), enabled, "after the agent");
    }

    // gc() also sweeps, which is what destroys a WebAssembly.Module that died.
    const collectUntil = condition => {
        for (let i = 0; i < 100 && !condition(); ++i)
            gc();
        return condition();
    };

    // The cache keeps no Module alive.
    if (enabled) {
        const count = 32;
        const before = $vm.wasmModuleSharing().sharedModules;
        for (let i = 0; i < count; ++i) {
            const bytes = moduleBytes("collected " + i);
            new WebAssembly.Module(bytes);
            shouldBe($vm.wasmModuleSharing(new WebAssembly.Module(bytes)).sharedSourceSize, bytes.length, "collected " + i + " was in the cache");
        }
        shouldBe(collectUntil(() => $vm.wasmModuleSharing().sharedModules <= before + count / 2), true, "dead modules leave the cache");
    }

    // Unless it is asked to: then the Modules that were handed out last stay alive, up to a size of source, and a
    // Module is shared from the first compile.
    if (enabled) {
        const count = 20;
        const size = moduleBytes("recent 00").length;
        const load = i => new WebAssembly.Module(moduleBytes("recent " + String(i).padStart(2, "0")));
        const isShared = i => $vm.wasmModuleSharing(load(i)).sharedSourceSize > 0;
        gc();
        const before = $vm.wasmModuleSharing().sharedModules;
        $vm.keepRecentlySharedWasmModules(3 * size);
        shouldBe(isShared(0), true, "recent: shared from the first compile");
        for (let i = 1; i < count; ++i)
            load(i);
        let statistics = $vm.wasmModuleSharing();
        shouldBe(statistics.recentModules, 3, "recent: as many as fit");
        shouldBe(statistics.recentSourceBytes, 3 * size, "recent: their size");
        // 17, 18 and 19 are kept alive. Using 17 makes 18 the one that goes for the next module.
        load(17);
        const streamed = await $vm.createWasmStreamingCompilerForCompile(compiler => compiler.addBytes(moduleBytes("recent 20")));
        shouldBe($vm.wasmModuleSharing(streamed).sharedSourceSize, size, "recent: a stream is shared from the first compile");
        // 19, 17 and 20 are kept alive now. Nothing keeps the others alive once the collector ran.
        shouldBe(collectUntil(() => $vm.wasmModuleSharing().sharedModules <= before + count / 2), true, "recent: the others are collected");
        const kept = $vm.wasmModuleSharing().sharedModules;
        for (const i of [19, 17, 20])
            shouldBe(isShared(i), true, "recent: " + i + " is found");
        shouldBe($vm.wasmModuleSharing().sharedModules <= kept, true, "recent: and they were not compiled again");
        shouldBe($vm.wasmModuleSharing().recentModules, 3, "recent: still three");
        // A module over the limit is not kept, and pushes nothing out.
        new WebAssembly.Module(moduleBytes("recent big", 7, "x".repeat(3 * size)));
        statistics = $vm.wasmModuleSharing();
        shouldBe(statistics.recentModules, 3, "recent: a module over the limit");
        shouldBe(statistics.recentSourceBytes, 3 * size, "recent: a module over the limit, size");

        $vm.keepRecentlySharedWasmModules(0);
        statistics = $vm.wasmModuleSharing();
        shouldBe(statistics.recentModules, 0, "recent: off");
        shouldBe(statistics.recentSourceBytes, 0, "recent: off, size");
    }
}

main().catch(function (error) {
    print(String(error));
    print(String(error.stack));
    $vm.abort();
});
