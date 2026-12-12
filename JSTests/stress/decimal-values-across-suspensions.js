//@ requireOptions("--useDecimal=1")

// A value that goes around a loop comes out of the frame of a generator, or is what resumes it.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${String(expected)} but got ${String(actual)}`);
}

const D = text => new Decimal(text);
const amounts = ["0.25", "0.75", "1.5", "2.5"].map(D);
const names = list => {
    let ids = new Map;
    return list.map(value => {
        if (!ids.has(value))
            ids.set(value, ids.size);
        return ids.get(value) + ":" + String(value);
    }).join(" ");
};

function* yields(list, mask) { let total = new Decimal(0); for (let i = 0; i < list.length; i++) { total = total.add(list[i]); if (mask >> i & 1) yield total; } return total; }
function* resumed(list) { let total = yield; for (let x of list) total = total.add(x); return total; }
function* tested(list) { let total = yield; for (let x of list) total = total ? total.add(x) : x; return total; }
const all = it => { let seen = []; for (;;) { let { done, value } = it.next(); seen.push(value); if (done) return names(seen); } };
const from = (f, list, start) => { let it = f(list); it.next(); return it.next(start).value; };
class Other extends Decimal { add() { return D("42"); } }
for (let round = 0; round < 2; round++) {
    for (let i = 0; i < testLoopCount / 4; i++) {
        shouldBe(all(yields(amounts, 0)), "0:5");
        shouldBe(all(yields(amounts, 10)), "0:1 1:5 1:5");
        shouldBe(from(resumed, amounts, amounts[0]).toString(), "5.25");
        shouldBe(from(resumed, [], amounts[0]), amounts[0]);
        shouldBe(from(tested, amounts, i & 1 ? amounts[0] : null).toString(), i & 1 ? "5.25" : "5");
    }
    shouldBe(from(resumed, [], null), null);
    shouldBe(from(resumed, [], "text"), "text");
    shouldBe(from(resumed, amounts, new Other(1)).toString(), "46.75");
    shouldBe(from(resumed, amounts, { add: () => amounts[0] }).toString(), "5");
}
