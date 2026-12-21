function shouldBe(actual, expected)
{
    if (actual !== expected)
        throw new Error(`bad value: expected:(${expected}),actual:(${actual})`);
}

function concat(n) { return "" + n; }
noInline(concat);
function prefixed(n) { return ("n" + n).slice(1); }
noInline(prefixed);
function template(n) { return `${n}`; }
noInline(template);
function viaString(n) { return String(n); }
noInline(viaString);
function viaToString(n) { return n.toString(); }
noInline(viaToString);
function viaRadix10(n) { return n.toString(10); }
noInline(viaRadix10);
function viaJoin(n) { return [n].join(); }
noInline(viaJoin);

const conversions = [concat, prefixed, template, viaString, viaToString, viaRadix10, viaJoin];

// The digits, without a number to string conversion.
function decimal(n)
{
    if (!n)
        return "0";
    let negative = n < 0;
    n = Math.abs(n);
    let digits = "";
    while (n > 0) {
        digits = String.fromCharCode(48 + n % 10) + digits;
        n = Math.floor(n / 10);
    }
    return negative ? "-" + digits : digits;
}

// Each value misses the cache.
for (let i = 1024; i < 1024 + 20000; ++i) {
    let expected = decimal(i);
    shouldBe(concat(i), expected);
    shouldBe(prefixed(-i), "-" + expected);
}

// Each value is a hit after its first conversion.
for (let i = 0; i < 20000; ++i) {
    let n = 1000000 + (i & 7);
    shouldBe(conversions[i % conversions.length](n), "100000" + (i & 7));
}

// The String side of an entry first, then the JSString side, and the other way around.
for (let i = 0; i < 5000; ++i) {
    let n = 2000000 + 2 * i;
    shouldBe(viaJoin(n), decimal(n));
    shouldBe(concat(n), decimal(n));
    shouldBe(viaJoin(n), decimal(n));
    shouldBe(concat(n + 1), decimal(n + 1));
    shouldBe(viaJoin(n + 1), decimal(n + 1));
    shouldBe(concat(n + 1), decimal(n + 1));
}

// A collection empties the JSString side, and the next conversion wraps the string that the entry kept.
{
    let values = [1024, 4096, 65536, 1234567, -1234567, 2147483647, -2147483648, 0.5, 1234.5, 2 ** 40 + 1];
    let expected = ["1024", "4096", "65536", "1234567", "-1234567", "2147483647", "-2147483648", "0.5", "1234.5", "1099511627777"];
    for (let round = 0; round < 4; ++round) {
        for (let i = 0; i < values.length; ++i) {
            for (let conversion of conversions)
                shouldBe(conversion(values[i]), expected[i]);
        }
        fullGC();
    }
}

// The small integers, which have a table of their own.
for (let round = 0; round < 3; ++round) {
    for (let i = 0; i < 1024; ++i)
        shouldBe(conversions[(i + round) % conversions.length](i), decimal(i));
    fullGC();
}

// Doubles, and integers that are not int32.
for (let i = 0; i < 20000; ++i) {
    shouldBe(concat(i + 0.5), decimal(i) + ".5");
    shouldBe(viaString(-i - 0.25), "-" + decimal(i) + ".25");
    let n = 2 ** 40 + i;
    shouldBe(concat(n), decimal(n));
    shouldBe(viaToString(-n), "-" + decimal(n));
    shouldBe(BigInt(n).toString(), decimal(n));
}

// A string of the cache is a key like any other string.
{
    let map = new Map;
    let object = { };
    for (let i = 1024; i < 1024 + 5000; ++i) {
        map.set(concat(i), i);
        object[viaString(i + 0.5)] = i;
    }
    for (let i = 1024; i < 1024 + 5000; ++i) {
        shouldBe(map.get(decimal(i)), i);
        shouldBe(object[decimal(i) + ".5"], i);
    }
}
