//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=500", "--thresholdForFTLOptimizeSoon=200")
//@ runDefault("--validateGraphAtEachPhase=1")

const one = new Decimal(1), list = Array.from({ length: 50 }, (_, i) => ({ amount: new Decimal(i + 1) }));
class Inner { constructor(sum) { this.sum = sum; } }
class Outer { constructor(inner) { this.inner = inner; } }
class Empty { sum; }
function expect(actual, expected) {
    if (String(actual) !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

// Two variables change places next to an object of two levels.
function swaps(list, start) {
    let a = start, b = start, t = new Outer(new Inner(one));
    try {
        for (const x of list) {
            globalThis.missing = t.inner.missing;
            [a, b] = [b, a];
            t = new Outer(new Inner(a.sum.add(x.amount).round(1)));
        }
    } catch { }
    return [b];
}

// An object that is made ahead of a call, or not, meets another where there is no loop.
async function subtracts(box, list) {
    for (const x of list)
        box.sum = box.sum.subtract(x.amount);
}
async function waits(list) {
    for (let i = 0; i < 600; ++i) {
        const start = i < 0 ? new Inner("a") : new Inner(one), box = { sum: start.sum }, spare = { }, alias = i >= 0 ? box : spare;
        try {
            await subtracts(box, list, alias);
        } catch { }
        expect(box.sum, "-1274");
    }
}

// What is stored follows from a sum that only an object of the turn holds.
function passes(list, from) {
    for (let i = 0; i < list.length; ++i) {
        const held = new Inner(from.inner.sum.add(one));
        new Empty;
        globalThis.last = held.sum.add(list[i].amount);
    }
    return [from];
}

for (let i = 0; i < 400; ++i) {
    const start = new Inner(one);
    expect(swaps(list, start)[0] === start, "true");
    passes(list, new Outer(start));
    expect(last, "52");
}
waits(list).catch($vm.abort);
