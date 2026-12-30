//@ memoryHog!
//@ requireOptions("--useDollarVM=1")

import * as assert from "../assert.js"

async function main() {
    // Where the footprint is the resident set, it includes the shell's own code: count only what the test adds.
    let footprintAtStart = MemoryFootprint().current;
    let bytes = read('initialize-100k-functions.wasm', 'binary');
    await WebAssembly.compile(bytes).then((module) => {
        var growth = MemoryFootprint().peak - footprintAtStart;
        if (growth > 100_000_000) {
            print("Peak memory footprint grew by more than 100000000: " + growth);
            $vm.abort()
        }
        return 0;
    });
}

await assert.asyncTest(main());

