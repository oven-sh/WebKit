//@ requireOptions("--useJSThreads=1", "--useTemporal=1")
load("./resources/harness.js", "caller relative");

const day = 86400000;
const json = JSON.stringify;
const text = "One two. \u{1F468}‍\u{1F469}‍\u{1F467} three four five";

// How to make an object, and how to use everything in it that is made at the first use or that has a position.
const cases = [
    [() => new Intl.Collator("de"), (o, n) => [o.compare("ä" + n, "b"), o.compare("a", "B" + n), o.resolvedOptions()]],
    [() => new Intl.NumberFormat("de"), (o, n) => [o.formatRange(n, 1000 + n), o.format(n * 1111.5), o.formatToParts(n), o.resolvedOptions()]],
    [() => new Intl.DateTimeFormat("de", { timeZone: "UTC" }), (o, n) => [
        o.resolvedOptions(), o.formatRange(n * day, 50 * day), o.format(n * day), o.formatToParts(n * day), o.format(new Temporal.PlainDate(2020, 1, 1 + n)),
    ]],
    [() => new Intl.RelativeTimeFormat("de"), (o, n) => [o.formatToParts(1000 ** n, "day"), o.format(-n, "hour"), o.resolvedOptions()]],
    [() => new Intl.DurationFormat("de", { style: "digital" }), (o, n) => [o.format({ days: n, hours: 1, minutes: n }), o.resolvedOptions()]],
    [() => new Intl.PluralRules("pl"), (o, n) => [o.select(n), o.selectRange(n, n + 2), o.resolvedOptions()]],
    [() => new Intl.ListFormat("de"), (o, n) => [o.format(["a", "b", `${n}`]), o.formatToParts(["a", `${n}`])]],
    [() => new Intl.DisplayNames("de", { type: "region" }), (o, n) => o.of(["US", "FR", "JP", "BR"][n])],
    [() => new Intl.Locale("de-DE-u-ca-gregory-hc-h23-x-y"), o => [`${o}`, `${o.maximize()}`, `${o.minimize()}`, o.baseName, o.language, o.script, o.region, o.calendar, o.hourCycle, o.numeric]],
    [() => new Intl.Segmenter("en", { granularity: "word" }), (o, n) => Array.from(o.segment(text.slice(n)), each => each.segment)],
    [() => new Intl.Segmenter("en", { granularity: "word" }).segment(text), (o, n) => [o.containing(9 * n), Array.from(o, each => each.index)]],
    [() => null, (_, n) => {
        const locale = ["de", "sv", "en", "fr"][n];
        return ["ä".localeCompare("z", locale), "ä".localeCompare("z"), (1234.5).toLocaleString(locale), n.toLocaleString(), new Date(n * day).toLocaleString()];
    }],
    [() => Temporal.ZonedDateTime.from("2020-03-01T12:00[America/New_York][u-ca=hebrew]"), (o, n) => [o.add({ months: n }), o.add({ days: 40 * n }).monthCode, o.offset]],
];

for (const [create, use] of cases) {
    const expected = [0, 1, 2, 3].map(n => json(use(create(), n)));
    const objects = Array.from({ length: 12 }, create);
    inParallel(4, n => {
        for (const object of objects) {
            for (let i = 0; i < 4; ++i)
                shouldBe(json(use(object, n)), expected[n]);
        }
    });
}

for (const [constructor, name] of [[Intl.Collator, "compare"], [Intl.NumberFormat, "format"], [Intl.DateTimeFormat, "format"]]) {
    const objects = Array.from({ length: 200 }, () => new constructor("en"));
    for (const functions of inParallel(4, () => objects.map(object => object[name])))
        functions.forEach((func, i) => shouldBe(func, objects[i][name]));
}

// Every segment goes to exactly one of the threads that share an iterator.
{
    const iterator = new Intl.Segmenter("en").segment("ab".repeat(2000))[Symbol.iterator]();
    const indices = inParallel(4, () => Array.from(iterator, each => {
        shouldBe(each.segment.length, 1);
        return each.index;
    })).flat();
    shouldBe(indices.length, 4000);
    shouldBe(new Set(indices).size, 4000);
}
