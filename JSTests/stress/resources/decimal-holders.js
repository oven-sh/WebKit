const D = text => new Decimal(text);
const amounts = ["0.25", "0.75", "1.5", "2.5", "0.5"].map(D), one = D("1"), ten = D("10");
// With the shape of an array that has an object in it.
const ones = ["", 1, 1, 1, 1].with(0, 1);
function names(list) {
    const ids = new Map;
    const name = value => {
        if (Object(value) !== value)
            return String(value);
        if (ids.has(value))
            return `#${ids.get(value)}`;
        ids.set(value, ids.size);
        if (value instanceof Decimal)
            return `#${ids.size - 1}:${value.toString()}`;
        return `#${ids.size - 1}${value.constructor.name}${Object.isFrozen(value) ? "!" : ""}{${[...Object.keys(value), "hidden"].map(key => `${key}=${name(value[key])}`)}}`;
    };
    return list.map(name).join(" ");
}
function keep(list, value) { list.push(value); }
noInline(keep);
function call(callee, value) { callee(value); }
noInline(call);

// How an object is made, how the next follows from t and x, and where the sum is.
const kinds = {
    record: ["", "{ sum: ten, other: one }", "{ sum: t.sum.add(x), other: t.other }", "sum"],
    pair: ["", "{ sum: ten, other: one }", "{ sum: t.sum.add(x), other: t.other.add(t.sum) }", "sum"],
    count: ["", "{ other: 2147483645, sum: ten }", "{ other: t.other + 1, sum: t.sum.add(x) }", "sum"],
    copy: ["", "{ sum: ten, other: one }", "{ ...t, sum: t.sum.add(x) }", "sum"],
    changed: ["", "{ sum: ten, other: one }", "(t.sum = t.sum.add(x), t)", "sum"],
    money: ["class Money { constructor(sum, other) { this.sum = sum; this.other = other; } add(x) { return new Money(this.sum.add(x), this.other); } }", "new Money(ten, one)", "t.add(x)", "sum"],
    hidden: ["class Money { #sum; other = one; constructor(sum) { this.#sum = sum; } #next(x) { return this.#sum.add(x); } add(x) { return new Money(this.#next(x)); } get hidden() { return this.#sum; } set hidden(sum) { this.#sum = sum; } }", "new Money(ten)", "t.add(x)", "hidden"],
    nested: ["", "{ inner: { sum: ten }, other: one }", "{ inner: { sum: t.inner.sum.add(x) }, other: t.other }", "inner.sum"],
};
const loops = {
    index: (first, turn) => `t = ${first}; for (let i = 0; i < list.length; i++) { const x = list[i], now = mask >> i & 1; ${turn} }`,
    reduce: (first, turn) => `t = list.reduce((t, x, i) => { const now = mask >> i & 1; ${turn} return t; }, ${first});`,
    each: (first, turn) => `t = ${first}; each(list, (x, i) => { const now = mask >> i & 1; ${turn} });`,
};
// What stands for t. Other code finds it with box.look(), but for the first.
let shared, numberOfCases = 0;
const places = { local: "t", variable: "u", field: "box.t", path: "box.inner.t", outer: "outer", global: "shared" };

// A turn sees t, x, i, now, seen, the objects start and alias, which are at times the same, NEXT, NEW, SUM and leave(), which is an exit in the
// turn whose number is an object. That changes start. What the code does has to be what a copy does that is not optimized, whether or not it
// has seen before what only some turns do.
function test(turn, { kind: kindNames = Object.keys(kinds), first: firsts = ["start", "NEW"], loop: loopNames = ["index"], place = "local", ahead = "", behind = "", collects = false } = { }) {
    const masks = [0, 1, 4, 10, 16, 31];
    for (const kind of kindNames) {
        const [declaration, fresh, next, sum] = kinds[kind];
        const spell = text => text.replaceAll("NEXT", next).replaceAll("NEW", fresh).replaceAll("SUM", sum).replaceAll("leave()", "count += numbers[i]").replace(/(?<!\w|\w\.)t\b(?!:)/g, places[place]);
        for (const [first, loop, masksSeen] of firsts.flatMap(first => loopNames.flatMap(loop => [[first, loop, [0]], [first, loop, masks]]))) {
            const make = copy => Function("keep", "call", "one", "ten", spell(`${declaration}; let outer;
            function each(list, f) { for (let i = 0; i < list.length; i++) f(list[i], i); } // ${copy}
            noInline(each);
            return [() => (NEW), object => { object.SUM = one; }, function(list, mask, numbers, start, alias, box) { // ${copy}
                "use strict";
                let seen = [], ${place == "local" || place == "variable" ? "t, " : ""}last, count = 0;
                ${place == "local" ? "" : "box.look = () => t;"}
                ${ahead}
                ${loops[loop](first, turn)}
                ${behind}
                return [t, last, count, ...seen];
            }, each];`))(keep, call, one, ten);
            const boxFor = start => ({ t: start, inner: { t: start }, spare: { t: start }, first: null, look() { } });
            const run = ([create, change, f], list, mask, at, isSame) => {
                const start = create(), alias = isSame ? start : create(), box = boxFor(start), found = [box.inner, box.spare];
                const numbers = at < 0 ? ones : ones.with(at, { valueOf() { change(start); found.push(box.look()); return 1; } });
                try {
                    const results = f(list, mask, numbers, start, alias, box);
                    if (collects && mask == 10)
                        fullGC();
                    return names([...results, start, alias, ten, one, ...amounts, ...found]);
                } catch (error) {
                    ++numberOfErrors;
                    return error.name + names([start, alias, box.look(), ...found]);
                }
            };
            // Or the code of the cases so far fills a small pool.
            if (!(++numberOfCases % 16))
                fullGC();
            let numberOfErrors = 0;
            const [plain, optimized] = ["plain", "optimized"].map(make);
            noDFG(plain[2]);
            noDFG(plain[3]);
            noInline(optimized[2]);
            for (let i = 0; i < testLoopCount / 8; i++) {
                try {
                    optimized[2](i % 9 ? amounts : [], masksSeen[i % masksSeen.length], ones, optimized[0](), optimized[0](), boxFor(optimized[0]()));
                } catch { }
            }
            for (const [list, mask, at, isSame] of [[[], 0, -1], ...masks.flatMap(mask => [[amounts, mask, -1, false], [amounts, mask, -1, true]]), [amounts, 0, 0], [amounts, 4, 2]]) {
                const actual = run(optimized, list, mask, at, isSame), expected = run(plain, list, mask, at, isSame);
                if (actual !== expected)
                    throw new Error(`${kind}, ${first}, ${loop}, ${turn}, ${mask}: expected ${expected} but got ${actual}`);
            }
            if (numberOfErrors > 4 * masks.length)
                throw new Error(`${kind}, ${first}, ${loop}, ${turn}: no turn ends`);
        }
    }
}
