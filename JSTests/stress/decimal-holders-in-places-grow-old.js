//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=100", "--largeHeapSize=300000", "--useConcurrentJIT=0", "--verifyGC=1")
//@ runDefault
//@ runDefault("--useConcurrentGC=0")

// An object that is written again has outlived collections, and is all that holds what is new in it.

const one = new Decimal(1);
function run(box, turns, waste) {
    for (let i = 1; i <= turns; ++i) {
        for (let k = 0; k < waste; ++k)
            box.waste = [k, i, k, i, k, i, k, i];
        if (box.total.note.turn !== i - 1)
            return -i;
        box.total = { sum: box.total.sum.add(one), note: { turn: i } };
    }
    return box.total.note.turn;
}
noInline(run);
for (let i = 0; i <= testLoopCount / 8; ++i) {
    const [turns, waste] = i < testLoopCount / 8 ? [10, 2] : [200, 2000], box = { total: { sum: one, note: { turn: 0 } }, waste: null };
    if (run(box, turns, waste) !== turns || !box.total.sum.equals(new Decimal(turns + 1)))
        throw new Error;
}
