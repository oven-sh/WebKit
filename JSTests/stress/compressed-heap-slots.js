// Values at the edges of each encoding of ENABLE(COMPRESSED_HEAP), through each kind of slot.

function same(actual, expected, what) {
    if (!Object.is(actual, expected))
        throw new Error(`${what}: expected ${String(expected)}, got ${String(actual)}`);
}
noInline(same);

const int32Hole = 0x6ead5b38;
const values = [
    0, -1, 2 ** 30 - 1, 2 ** 30, -(2 ** 29), -(2 ** 29) - 1, 2 ** 31 - 1, -(2 ** 31), int32Hole,
    0.5, -0, 2 ** 32, Infinity, NaN, undefined, null, true, false, "s", {}, 1n, Symbol(),
];

const old = { inline: 0 };
for (let i = 0; i < 20; ++i)
    old["p" + i] = 0;
let captured = 0;
function* generator(value) { let local = value; yield; yield local; }
function second(a, b) { return b; }
function rest(...array) { return array; }
function escape(value) { return value; }
noInline(escape);

const roundTrips = {
    inline(v) { old.inline = v; return escape(old).inline; },
    outOfLine(v) { old.p19 = v; return escape(old).p19; },
    fresh(v) { return escape({ a: 1, v }).v; },
    closure(v) { captured = v; escape(); return captured; },
    generator(v) { let g = generator(v); g.next(); return g.next().value; },
    literal(v) { return escape([1, v])[1]; },
    put(v) { let a = escape([1, 2, 3]); a[1] = v; return escape(a)[1]; },
    push(v) { let a = escape([1]); a.push(v); return a.pop(); },
    pushMany(v) { let a = escape([1]); a.push(2, v, 3); return a[2]; },
    unshift(v) { let a = escape([1]); a.unshift(v); return a.shift(); },
    slice(v) { return escape([1, 2, v]).slice(1)[1]; },
    concat(v) { return [1, 2 ** 30].concat([v])[2]; },
    splice(v) { let a = escape([1, 2]); a.splice(1, 0, v); return a[1]; },
    fill(v) { return new Array(3).fill(v)[2]; },
    with(v) { return [1, 2].with(1, v)[1]; },
    of(v) { return Array.of(1, v)[1]; },
    spread(v) { return [...escape([1, v])][1]; },
    apply(v) { return second.apply(null, escape([1, v])); },
    rest(v) { return escape(rest(1, v))[1]; },
    forOf(v) { for (let element of escape([v])) return element; },
    includes(v) { return escape([1, , v]).includes(v) && !escape([1, , 2]).includes(int32Hole) ? v : "missing"; },
    map(v) { return new Map().set(v, v).get(v); },
    // A copy must not see what is stored to the original later.
    spreadObject(v) { old.inline = old.p19 = v; let copy = { ...old }; old.inline = old.p19 = 7.5; same(copy.inline, v, "copy"); return copy.p19; },
    assign(v) { let o = escape({ v }); let copy = Object.assign({}, o); o.v = 7.5; return copy.v; },
    sliceThenPut(v) { let a = escape([null, v]); let copy = a.slice(); a[1] = 7.5; return copy[1]; },
};

for (let [name, roundTrip] of Object.entries(roundTrips)) {
    noInline(roundTrip);
    for (let i = 0; i < testLoopCount; ++i)
        same(roundTrip(i), i, name);
    for (let i = 0; i < testLoopCount; ++i) {
        let value = values[i % values.length];
        same(roundTrip(value), value, name);
    }
}

// Growing a large array whose elements got smaller.
for (let length of [1100, 5000]) {
    let array = Array.from({ length }, (_, i) => i + 0.5);
    for (let i = 0; i < length * 3; ++i)
        array.push(null);
    same(array[length - 1], length - 0.5, "grown");
}
