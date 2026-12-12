const D = text => new Decimal(text);
const amounts = ["0.25", "0.75", "1.5", "2.5", "0.5"].map(D), start = D("10");
// With the shape of an array that has an object in it.
const ones = ["", 1, 1, 1, 1].with(0, 1);
const names = list => {
    let ids = new Map;
    return list.map(value => {
        if (!ids.has(value))
            ids.set(value, ids.size);
        return ids.get(value) + (value instanceof Decimal ? ":" : "!") + String(value);
    }).join(" ");
};
function keep(list, value) { list.push(value); }
noInline(keep);
let lexical;

// The body sees x, i, mask, seen, the places below and leave(), which is an exit in the turn whose number is an object. That looks around. What
// the body does has to be what a copy does that is not optimized.
function test(body, ahead = "") {
    const make = copy => Function("keep", `return function(list, mask, numbers, a, b, rows, parameter, own) { // ${copy}
        let seen = [], sum = 0, captured = a.total, local, last = null;
        const record = { total: a.total }, read = () => [captured, parameter];
        ${ahead}
        for (let i = 0; i < list.length; i++) { const x = list[i]; ${body.replaceAll("leave()", "sum += numbers[i]")} }
        return [...seen, "|", sum, local, last, own, record.total, ...read()];
    }`)(keep);
    const run = (f, mask, at) => {
        const a = { total: start, other: start }, b = mask & 32 ? a : { total: start, other: start }, rows = [{ total: start }, { total: start }];
        const found = [], numbers = at < 0 ? ones : ones.with(at, { valueOf: function look() { found.push(String(a.total), String(lexical), String(look.caller.arguments[1])); return 1; } });
        lexical = start;
        return names([...f(amounts, mask, numbers, a, b, rows, start, undefined), ...found, a.total, a.other, b.total, lexical, ...rows.map(row => row.total), start, ...amounts]);
    };
    const plain = make("plain");
    noDFG(plain);
    const masks = [0, 4, 10, 31, 32, 36, 63];
    const f = make("optimized");
    noInline(f);
    for (let i = 0; i < testLoopCount / 4; i++)
        f(amounts, masks[i % masks.length], ones, { total: start, other: start }, { total: start, other: start }, [{ total: start }, { total: start }], lexical = start, undefined);
    for (const [mask, at] of [...masks.map(mask => [mask, -1]), [4, 2], [74, -1]]) {
        const actual = run(f, mask, at), expected = run(plain, mask, at);
        if (actual !== expected)
            throw new Error(`${body}, ${mask}: expected ${expected} but got ${actual}`);
    }
}
