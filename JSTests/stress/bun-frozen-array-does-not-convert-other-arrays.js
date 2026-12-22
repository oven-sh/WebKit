//@ skip if not $jitTests
//@ runDefault("--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=50", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--osrExitCountForReoptimization=10")
//@ runDefault("--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=50", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--osrExitCountForReoptimization=10", "--keepDenseArraysDense=1")
// A frozen array keeps its elements in copy-on-write storage and cannot be made writable. A site that stores into its arrays, or that gets arrays of
// several shapes, converts none of them because one was frozen: the other arrays keep the storage they have, the frozen one stays as it is and refuses
// the store in every tier, and the site is not compiled again and again. --keepDenseArraysDense=1: the same for an array that is frozen in place.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${String(expected)} but got ${String(actual)}`);
}

// A site that goes on failing is compiled again after 10, 30, 70, 150 and 310 exits.
const count = 600;
function shouldNotBeCompiledRepeatedly(site, name) {
    if ($vm.useDFGJIT() && numberOfDFGCompiles(site) > 4)
        throw new Error(`${name}: compiled ${numberOfDFGCompiles(site)} times`);
}

// False under --alwaysHaveABadTime=true: every array has slow-put array storage there.
const staysCopyOnWrite = !$vm.isHavingABadTime();

// A site says in which tier it got its array, before it uses it. Functions of the same source would share what their sites have seen.
var tierOfLastCall;
let numberOfSites = 0;
function makeSite(prologue, source) {
    const site = new Function("array", "value", `${prologue}tierOfLastCall = $vm.ftlTrue() ? "FTL" : $vm.dfgTrue() ? "DFG" : $vm.baselineJITTrue() ? "Baseline" : "LLInt"; ${source} /* ${++numberOfSites} */`);
    noInline(site);
    return site;
}

function shouldHaveGotFrozenArrayIn(tiers, name, tier, enabled) {
    if (enabled && !tiers[tier])
        throw new Error(`${name}: no frozen array came in ${tier}`);
}

// A literal has copy-on-write storage until the first store. The other arrays are writable from the beginning.
const kinds = [
    { mode: "ArrayWithInt32", make: () => [1, 2, 3], makeWritable: () => { const array = []; array.push(1, 2, 3); return array; }, value: 7 },
    { mode: "ArrayWithDouble", make: () => [1.5, 2.5, 3.5], makeWritable: () => { const array = []; array.push(1.5, 2.5, 3.5); return array; }, value: 7.5 },
    { mode: "ArrayWithContiguous", make: () => ["a", "b", "c"], makeWritable: () => { const array = []; array.push("a", "b", "c"); return array; }, value: "d" },
];

const afterStore = kind => String([kind.value, ...kind.make().slice(1)]);
const operations = [
    { name: "sloppy store", prologue: "", source: "array[0] = value;", throws: false, expected: afterStore },
    { name: "strict store", prologue: '"use strict"; ', source: "array[0] = value;", throws: true, expected: afterStore },
    { name: "push", prologue: "", source: "array.push(value);", throws: true, expected: kind => String([...kind.make(), kind.value]) },
];

function makeOrdinary(kind, i) {
    const array = i % 2 ? kind.make() : kind.makeWritable();
    shouldBe($vm.indexingMode(array), i % 2 && staysCopyOnWrite ? "CopyOnWrite" + kind.mode : kind.mode);
    return array;
}

// Nothing reads an element of the array before its storage is asked for: such a read would be a site of its own.
function useOrdinary(site, kind, expected, i) {
    const array = makeOrdinary(kind, i);
    site(array, kind.value);
    shouldBe($vm.indexingMode(array), kind.mode);
    shouldBe(String(array), expected);
}

function useFrozen(site, kind, operation, tiers) {
    const array = Object.freeze(kind.make());
    const mode = $vm.indexingMode(array);
    shouldBe(mode.startsWith("CopyOnWrite"), staysCopyOnWrite);
    let error = null;
    try {
        site(array, kind.value);
    } catch (e) {
        error = e;
    }
    tiers[tierOfLastCall] = true;
    shouldBe(error instanceof TypeError, operation.throws);
    shouldBe($vm.indexingMode(array), mode);
    shouldBe(String(array), String(kind.make()));
    shouldBe(Object.isFrozen(array), true);
}

for (const kind of kinds) {
    for (const operation of operations) {
        const expected = operation.expected(kind);

        // Frozen arrays from the first call on.
        let name = `${operation.name}, ${kind.mode}`;
        let site = makeSite(operation.prologue, operation.source);
        let tiers = { };
        for (let i = 0; i < count; ++i) {
            useFrozen(site, kind, operation, tiers);
            useOrdinary(site, kind, expected, i);
        }
        shouldHaveGotFrozenArrayIn(tiers, name, "LLInt", true);
        shouldHaveGotFrozenArrayIn(tiers, name, "DFG", $vm.useDFGJIT());
        shouldHaveGotFrozenArrayIn(tiers, name, "FTL", $vm.useDFGJIT() && $vm.useFTLJIT());
        shouldNotBeCompiledRepeatedly(site, name);

        // Frozen arrays after the site was compiled for the other arrays.
        name = `${operation.name}, ${kind.mode}, frozen arrays later`;
        site = makeSite(operation.prologue, operation.source);
        tiers = { };
        for (let i = 0; i < count; ++i)
            useOrdinary(site, kind, expected, i);
        for (let i = 0; i < count; ++i) {
            useFrozen(site, kind, operation, tiers);
            useOrdinary(site, kind, expected, i);
        }
        shouldHaveGotFrozenArrayIn(tiers, name, "DFG", $vm.useDFGJIT());
        shouldHaveGotFrozenArrayIn(tiers, name, "FTL", $vm.useDFGJIT() && $vm.useFTLJIT());
        shouldNotBeCompiledRepeatedly(site, name);

        // The same site where it is never optimized.
        name = `${operation.name}, ${kind.mode}, not optimized`;
        site = makeSite(operation.prologue, operation.source);
        noDFG(site);
        tiers = { };
        for (let i = 0; i < count / 4; ++i) {
            useFrozen(site, kind, operation, tiers);
            useOrdinary(site, kind, expected, i);
        }
        shouldHaveGotFrozenArrayIn(tiers, name, "LLInt", true);
        shouldHaveGotFrozenArrayIn(tiers, name, "Baseline", $vm.useJIT());
    }
}

// The arrays of a site are not converted to the shape of a frozen array either. An array that is frozen without elements is Contiguous where it gets
// copy-on-write storage. Where it gets array storage, array-without-elements-should-not-be-converted-to-array-storage-by-frozen-array.js has it.
const frozenShapes = [
    { name: "frozen strings", make: () => Object.freeze(["a", "b", "c"]), first: "a" },
    { name: "frozen array without elements", make: () => Object.freeze([]), first: undefined },
].filter(shape => $vm.indexingMode(shape.make()).startsWith("CopyOnWrite"));

const mixedOperations = [
    { name: "read", source: "return array[0];", stores: false },
    { name: "sloppy store", source: "array[0] = value;", stores: true },
];

for (const shape of frozenShapes) {
    for (const operation of mixedOperations) {
        const name = `${operation.name}, Int32 arrays and ${shape.name}`;
        const site = makeSite("", operation.source);
        const tiers = { };
        for (let i = 0; i < count; ++i) {
            const frozen = shape.make();
            const mode = $vm.indexingMode(frozen);
            const text = String(frozen);
            shouldBe(site(frozen, 7), operation.stores ? undefined : shape.first);
            tiers[tierOfLastCall] = true;
            shouldBe($vm.indexingMode(frozen), mode);
            shouldBe(String(frozen), text);
            shouldBe(Object.isFrozen(frozen), true);

            const array = makeOrdinary(kinds[0], i);
            const modeBefore = $vm.indexingMode(array);
            shouldBe(site(array, 7), operation.stores ? undefined : 1);
            shouldBe($vm.indexingMode(array), operation.stores ? "ArrayWithInt32" : modeBefore);
            shouldBe(String(array), operation.stores ? "7,2,3" : "1,2,3");
        }
        shouldHaveGotFrozenArrayIn(tiers, name, "LLInt", true);
        shouldHaveGotFrozenArrayIn(tiers, name, "DFG", $vm.useDFGJIT());
        shouldHaveGotFrozenArrayIn(tiers, name, "FTL", $vm.useDFGJIT() && $vm.useFTLJIT());
        shouldNotBeCompiledRepeatedly(site, name);
    }
}
