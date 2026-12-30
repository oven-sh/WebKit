function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

// Without a requested locale, the available ones are not listed. The result is the same as when none of them matches.
const defaultLocale = new Intl.Collator().resolvedOptions().locale;
for (const localeMatcher of ["lookup", "best fit"]) {
    const localeFor = locales => new Intl.Segmenter(locales, { localeMatcher }).resolvedOptions().locale;
    shouldBe(localeFor(undefined), defaultLocale);
    shouldBe(localeFor([]), defaultLocale);
    shouldBe(localeFor("zxx"), defaultLocale);
    shouldBe(localeFor("ja"), "ja");
    shouldBe(localeFor(["zxx", "de"]), "de");
}
shouldBe(Intl.Segmenter.supportedLocalesOf(["ja", "zxx"]).join(), "ja");

const segmentsOf = (text, granularity) => Array.from(new Intl.Segmenter(undefined, { granularity }).segment(text), part => part.segment).join("|");
shouldBe(segmentsOf("e\u0301\u{1F1EF}\u{1F1F5}x", "grapheme"), "e\u0301|\u{1F1EF}\u{1F1F5}|x");
shouldBe(segmentsOf("one two", "word"), "one| |two");
shouldBe(segmentsOf("One. Two.", "sentence"), "One. |Two.");
