//@ requireOptions("--useDecimal=1", "--maximumFunctionForClosureCallInlineCandidateBytecodeCostForDFG=1000", "--maximumFunctionForClosureCallInlineCandidateBytecodeCostForFTL=1000")

// The body of a generator is a part of the code that resumes it, and leaves its variables in the generator.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

const amounts = ["0.25", "0.75", "1.5", "2.5"].map(text => new Decimal(text));
const ones = ["", 1, 1, 1].with(0, 1);
const names = list => {
    let ids = new Map;
    return list.map(value => {
        if (!ids.has(value))
            ids.set(value, ids.size);
        return ids.get(value) + ":" + String(value);
    }).join(" ");
};

// An exit between the steps, and what keeps the generator, find the same objects.
function* holds(x) {
    const shown = x.add(x), hidden = shown.add(x), same = hidden;
    const back = yield shown;
    return [back, hidden, same];
}
let kept;
for (const keep of ["", "kept = it;"]) {
    const steps = Function("holds", `return function (x, numbers, ends) {
        const it = holds(x), first = it.next().value;
        ${keep}
        const sum = numbers[0] + 1;
        return [first, ends ? it.next(first).value : [], sum];
    }`)(holds);
    noInline(steps);
    for (const number of [0.5, "1"]) {
        for (let i = 0; i < testLoopCount * 2; i++)
            steps(amounts[i & 3], ones, !!(i & 63));
        shouldBe(names(steps(amounts[0], ones.with(0, number), true).flat()), `0:0.5 0:0.5 1:0.75 1:0.75 2:${number + 1}`);
        if (keep) {
            const [first] = steps(amounts[0], ones, false);
            shouldBe(names([first, ...kept.next(first).value]), "0:0.5 0:0.5 1:0.75 1:0.75");
        }
    }
}

// What it holds between the turns of a loop is not written over. Unless something keeps the generator, only an exit makes it.
for (const [keep, shown, whenShown] of [["", "mask >> i + 4 & 1 ? total : null", "0:1 1:2.5 2:5 1:2.5 2:5 3:"], ["kept = it;", "null", "0:2.5 1:5 2:"]]) {
    const totals = holds.constructor("list", "mask", `
        let total = list[0], before = total;
        for (let i = 1; i < list.length; i++) {
            if (mask >> i & 1)
                before = total;
            total = total.add(list[i]);
            yield ${shown};
        }
        return [before, total];`);
    const drain = Function("totals", `return function (list, mask, numbers) {
        const it = totals(list, mask), seen = [];
        ${keep}
        let sum = 0;
        for (let i = 0; i < list.length; i++) {
            const { value } = it.next();
            sum += numbers[i];
            if (value)
                seen.push(value);
        }
        return [seen, sum];
    }`)(totals);
    noInline(drain);
    for (const numbers of [ones, ones.with(1, 0.5), ones.with(2, "")]) {
        for (let i = 0; i < testLoopCount * 2; i++)
            drain(amounts, i & 1 ? 0 : 0x44, ones);
        for (const [mask, expected] of [[0, "0:0.25 1:5 2:"], [0x08, "0:2.5 1:5 2:"], [0xe8, whenShown]])
            shouldBe(names(drain(amounts, mask, numbers).flat(2)), expected + numbers.reduce((a, b) => a + b, 0));
    }
}
