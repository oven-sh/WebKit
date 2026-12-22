// A locale identifier is canonicalized with CLDR's alias tables (UTS #35 Annex C): a deprecated language,
// script, region, variant or subdivision is replaced, wherever a language tag enters Intl.
// The canonical forms are those of icu::Locale::createCanonical() in ICU 79.1 (icu/source.json). A newer CLDR can
// change a replacement.

function shouldBe(actual, expected)
{
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

function shouldThrow(run, errorType)
{
    let thrown = null;
    try {
        run();
    } catch (error) {
        thrown = error;
    }
    if (!(thrown instanceof errorType))
        throw new Error(`expected ${errorType.name} but got ${thrown}`);
}

const canonicalForms = {
    // A language.
    "fre": "fr",
    "iw": "he",
    "mo": "ro",
    "tl": "fil",
    "cmn": "zh",
    "jw": "jv",
    // A language whose replacement has a script or a region. The tag's own script or region stays.
    "sh": "sr-Latn",
    "sh-Cyrl": "sr-Cyrl",
    "sh-BA": "sr-Latn-BA",
    "cnr": "sr-ME",
    "cnr-BA": "sr-BA",
    "prs": "fa-AF",
    "swc": "sw-CD",
    "fre-CA": "fr-CA",
    "cmn-Hant-TW": "zh-Hant-TW",
    // A language with a region, and a language with a variant.
    "sgn-DE": "gsg",
    "sgn-US": "ase",
    "hy-arevela": "hy",
    "hy-arevmda": "hyw",
    "aa-saaho": "ssy",
    "zh-guoyu": "zh",
    "art-lojban": "jbo",
    "no-bokmal": "nb",
    "no-nynorsk": "nn",
    "und-arevela": "und",
    "und-aaland": "und-AX",
    // A region.
    "en-UK": "en-GB",
    "de-DD": "de-DE",
    "en-BU": "en-MM",
    "en-ZR": "en-CD",
    "en-840": "en-US",
    "de-276": "de-DE",
    // A region that several regions replace: the one the language is most likely in, or the first.
    "ru-SU": "ru-RU",
    "hy-SU": "hy-AM",
    "und-SU": "und-RU",
    "und-Armn-SU": "und-Armn-AM",
    "sr-YU": "sr-RS",
    "en-YU": "en-RS",
    "nl-AN": "nl-CW",
    // A script, and a variant.
    "und-Qaai": "und-Zinh",
    "el-polytoni": "el-polyton",
    "und-heploc": "und-alalc97",
    "ja-Latn-hepburn-heploc": "ja-Latn-alalc97",
    // A subdivision in "rg" or "sd".
    "en-u-sd-cn11": "en-u-sd-cnbj",
    "en-u-rg-no23": "en-u-rg-no50",
    // The language of a "t" extension, and the order of its fields.
    "und-t-iw-m0-names": "und-t-he-m0-prprname",
    "und-t-sh-latn": "und-t-sr-latn",
    "en-t-hi-h0-hybrid-d0-fwidth": "en-t-hi-d0-fwidth-h0-hybrid",
    // Several at once, and a locale ID that is longer than the buffer it starts in.
    "sh-YU-polytoni-u-sd-cn11": "sr-Latn-RS-polyton-u-sd-cnbj",
    "fre-Latn-FR-u-ca-gregory-co-phonebk-nu-latn": "fr-Latn-FR-u-ca-gregory-co-phonebk-nu-latn",
    "fre-UK-u-ca-gregory-co-phonebk-cu-eur-em-default-hc-h23-ks-level1-lb-strict-lw-normal-ms-metric-nu-latn-rg-no23-sd-cn11-ss-none-tz-atvie-va-posix":
        "fr-GB-u-ca-gregory-co-phonebk-cu-eur-em-default-hc-h23-ks-level1-lb-strict-lw-normal-ms-metric-nu-latn-rg-no50-sd-cnbj-ss-none-tz-atvie-va-posix",
    // Nothing to replace.
    "en": "en",
    "en-US": "en-US",
    "de-DE": "de-DE",
    "no": "no",
    "nb": "nb",
    "zh-Hant-TW": "zh-Hant-TW",
    "sr-Latn-RS": "sr-Latn-RS",
    "es-419": "es-419",
    "ca-ES-valencia": "ca-ES-valencia",
    "en-US-u-ca-gregory": "en-US-u-ca-gregory",
    "de-u-co-phonebk-nu-latn": "de-u-co-phonebk-nu-latn",
    "und": "und",
    "und-Latn": "und-Latn",
    "und-US": "und-US",
    "und-u-ca-gregory": "und-u-ca-gregory",
    "und-x-private": "und-x-private",
};

for (const [tag, canonical] of Object.entries(canonicalForms)) {
    shouldBe(Intl.getCanonicalLocales(tag)[0], canonical);
    shouldBe(new Intl.Locale(tag).toString(), canonical);
    // A canonical form is its own canonical form.
    shouldBe(Intl.getCanonicalLocales(canonical)[0], canonical);
    shouldBe(new Intl.Locale(new Intl.Locale(tag)).toString(), canonical);
}

// The table of ICU's own test of AliasReplacer (LocaleTest::TestCanonicalize in icu4c/source/test/intltest/loctest.cpp
// of ICU 79.1, and the two rows that ICU-23561 added). Take the new rows when the replacer follows a newer ICU.
const rowsOfICU = [
    ["no-BOKMAL", "nb"],
    ["no-Cyrl-ID-BOKMAL-u-ca-japanese", "nb-Cyrl-ID-u-ca-japanese"],
    ["no-Cyrl-ID-1901-BOKMAL-xsistemo-u-ca-japanese", "nb-Cyrl-ID-1901-xsistemo-u-ca-japanese"],
    ["no-Cyrl-ID-1901-BOKMAL-u-ca-japanese", "nb-Cyrl-ID-1901-u-ca-japanese"],
    ["no-Cyrl-ID-BOKMAL-xsistemo-u-ca-japanese", "nb-Cyrl-ID-xsistemo-u-ca-japanese"],
    ["no-NYNORSK", "nn"],
    ["no-Cyrl-ID-NYNORSK-u-ca-japanese", "nn-Cyrl-ID-u-ca-japanese"],
    ["aa-SAAHO", "ssy"],
    ["aa-Deva-IN-SAAHO-u-ca-japanese", "ssy-Deva-IN-u-ca-japanese"],
    ["aam", "aas"],
    ["aam-Cyrl-ID-3456-u-ca-japanese", "aas-Cyrl-ID-3456-u-ca-japanese"],
    ["sh", "sr-Latn"],
    ["sh-Cyrl", "sr-Cyrl"],
    ["sh-ID-3456-u-ca-roc", "sr-Latn-ID-3456-u-ca-roc"],
    ["prs", "fa-AF"],
    ["prs-RU", "fa-RU"],
    ["prs-Cyrl-1009-u-ca-roc", "fa-Cyrl-AF-1009-u-ca-roc"],
    ["pa-IN", "pa-IN"],
    ["pa-Latn-IN", "pa-Latn-IN"],
    ["pa-IN-5678-u-ca-hindi", "pa-IN-5678-u-ca-hindi"],
    ["ky-Cyrl-KG", "ky-Cyrl-KG"],
    ["ky-Cyrl-KG-3456-u-ca-roc", "ky-Cyrl-KG-3456-u-ca-roc"],
    ["en-Qaai", "en-Zinh"],
    ["en-554", "en-NZ"],
    ["en-554-u-nu-arab", "en-NZ-u-nu-arab"],
    ["ru-172-1234", "ru-RU-1234"],
    ["ru-172-1234-u-nu-latn", "ru-RU-1234-u-nu-latn"],
    ["uz-172", "uz-UZ"],
    ["uz-Cyrl-172", "uz-Cyrl-UZ"],
    ["uz-Bopo-172", "uz-Bopo-UZ"],
    ["uz-Cyrl-172-5678-u-nu-latn", "uz-Cyrl-UZ-5678-u-nu-latn"],
    ["fr-172", "fr-RU"],
    ["ja-Latn-hepburn-heploc", "ja-Latn-alalc97"],
    ["aaa-Fooo-SU", "aaa-Fooo-RU"],
    ["ku-Arab-NT", "ku-Arab-IQ"],
    ["und-u-rg-no23", "und-u-rg-no50"],
    ["und-u-rg-cn11", "und-u-rg-cnbj"],
    ["und-u-rg-cz10a", "und-u-rg-cz110"],
    ["und-u-rg-fra", "und-u-rg-frges"],
    ["und-u-rg-frg", "und-u-rg-frges"],
    ["und-u-rg-lud", "und-u-rg-lucl"],
    ["und-NO-u-sd-no23", "und-NO-u-sd-no50"],
    ["und-CN-u-sd-cn11", "und-CN-u-sd-cnbj"],
    ["und-CZ-u-sd-cz10a", "und-CZ-u-sd-cz110"],
    ["und-FR-u-sd-fra", "und-FR-u-sd-frges"],
    ["und-FR-u-sd-frg", "und-FR-u-sd-frges"],
    ["und-LU-u-sd-lud", "und-LU-u-sd-lucl"],
    ["und-u-rg-fi01", "und-u-rg-axzzzz"],
    ["und-u-rg-frcp", "und-u-rg-cpzzzz"],
    ["und-u-rg-frpm", "und-u-rg-pmzzzz"],
    ["und-u-rg-usvi", "und-u-rg-vizzzz"],
    ["und-u-rg-cn91", "und-u-rg-hkzzzz"],
    ["und-u-rg-nlaw", "und-u-rg-awzzzz"],
    ["und-NO-u-sd-frre", "und-NO-u-sd-rezzzz"],
    ["und-CN-u-sd-nlcw", "und-CN-u-sd-cwzzzz"],
    ["und-CZ-u-sd-usgu", "und-CZ-u-sd-guzzzz"],
    ["und-FR-u-sd-shta", "und-FR-u-sd-tazzzz"],
    ["und-FR-u-sd-cn71", "und-FR-u-sd-twzzzz"],
    ["cel-gaulish", "xtg"],
    ["ja-kana-jp-t-it-latn-it", "ja-Kana-JP-t-it-latn-it"],
    ["und-t-zh-hani-tw", "und-t-zh-hani-tw"],
    ["und-cyrl-t-und-Latn", "und-Cyrl-t-und-latn"],
    ["und-u-ca-roc-t-zh", "und-t-zh-u-ca-roc"],
    ["sl-t-sl-rozaj-biske-1994", "sl-t-sl-1994-biske-rozaj"],
    ["DE-T-lv-M0-DIN", "de-t-lv-m0-din"],
    ["DE-T-M0-DIN-K0-QWERTZ", "de-t-k0-qwertz-m0-din"],
    ["DE-T-lv-M0-DIN-K0-QWERTZ", "de-t-lv-k0-qwertz-m0-din"],
    ["en-t-m0-true", "en-t-m0-true"],
    ["en-t-iw", "en-t-he"],
    ["en-t-hy-latn-SU", "en-t-hy-latn-am"],
    ["ru-t-ru-cyrl-SU", "ru-t-ru-cyrl-ru"],
    ["fr-t-fr-172", "fr-t-fr-ru"],
    ["und-t-no-latn-BOKMAL", "und-t-nb-latn"],
    ["und-t-sgn-qAAi-NL", "und-t-dse-zinh"],
    ["en-t-m0-NaMeS", "en-t-m0-prprname"],
    ["en-t-s0-ascii-d0-NaMe", "en-t-d0-charname-s0-ascii"],
    ["sh-Qaai-840-heploc-polytoni", "sr-Zinh-US-alalc97-polyton"],
    ["sh-Qaai-840-aaland-arevela-arevmda-bokmal-hakka-lojban-nynorsk-saaho-xiang-heploc-polytoni", "sr-Zinh-US-alalc97-polyton"],
];
for (const [tag, canonical] of rowsOfICU)
    shouldBe(Intl.getCanonicalLocales(tag)[0], canonical);

// A "t" extension changes without a deprecated subtag too: the variants of its language and its fields are sorted
// (test262's transformed-ext-canonical.js).
shouldBe(Intl.getCanonicalLocales("en-t-de-1996-1901")[0], "en-t-de-1901-1996");
shouldBe(Intl.getCanonicalLocales("en-t-und-m0-ungegn-d0-fwidth")[0], "en-t-und-d0-fwidth-m0-ungegn");
// ICU turns the variant "posix" of that language into a keyword, and the extension is lost. icu::Locale::canonicalize()
// and so V8 do the same. ECMA-402 keeps the extension.
shouldBe(Intl.getCanonicalLocales("en-t-en-us-posix")[0], "en");

// Tags that differ only in an alias are one locale.
shouldBe(Intl.getCanonicalLocales(["fr", "fre", "FRE", "fra"]).join(), "fr");
shouldBe(Intl.getCanonicalLocales(["sh", "tl", "cmn", "no"]).join(), "sr-Latn,fil,zh,no");

// Intl.Locale canonicalizes the tag, applies the options, and canonicalizes again. So "SU" is replaced for
// "und-Armn", before the language becomes "ru", and an option is replaced too.
shouldBe(new Intl.Locale("und-Armn-SU", { language: "ru" }).toString(), "ru-Armn-AM");
shouldBe(new Intl.Locale("en", { region: "uk" }).toString(), "en-GB");
shouldBe(new Intl.Locale("fre", { region: "uk" }).toString(), "fr-GB");
shouldBe(new Intl.Locale("und", { language: "sh" }).toString(), "sr-Latn");
shouldBe(new Intl.Locale("sh", { region: "BA" }).toString(), "sr-Latn-BA");
shouldBe(new Intl.Locale("und", { script: "Qaai" }).toString(), "und-Zinh");
shouldBe(new Intl.Locale("ja-Latn", { variants: "hepburn-heploc" }).toString(), "ja-Latn-alalc97");
shouldBe(new Intl.Locale("fre", { calendar: "gregory" }).toString(), "fr-u-ca-gregory");

// What Intl.Locale derives from the identifier follows the canonical form.
{
    const serboCroatian = new Intl.Locale("sh");
    shouldBe(serboCroatian.language, "sr");
    shouldBe(serboCroatian.script, "Latn");
    shouldBe(serboCroatian.baseName, "sr-Latn");
    shouldBe(serboCroatian.maximize().toString(), "sr-Latn-RS");
    const unitedKingdom = new Intl.Locale("en-uk");
    shouldBe(unitedKingdom.region, "GB");
    shouldBe(unitedKingdom.baseName, "en-GB");
    shouldBe(unitedKingdom.maximize().toString(), "en-Latn-GB");
    shouldBe(new Intl.Locale("iw-Hebr-IL").minimize().toString(), "he");
}

// Every constructor, and every function that takes a locale, resolves the canonical form.
shouldBe(new Intl.NumberFormat("fre").resolvedOptions().locale, "fr");
shouldBe(new Intl.DateTimeFormat("iw").resolvedOptions().locale, "he");
shouldBe(new Intl.Collator("sh").resolvedOptions().locale, "sr-Latn");
shouldBe(new Intl.PluralRules("tl").resolvedOptions().locale, "fil");
shouldBe(new Intl.RelativeTimeFormat("mo").resolvedOptions().locale, "ro");
shouldBe(new Intl.ListFormat("fre-CA").resolvedOptions().locale, "fr-CA");
shouldBe(new Intl.DisplayNames("fre", { type: "region" }).resolvedOptions().locale, "fr");
shouldBe(new Intl.Segmenter("fre").resolvedOptions().locale, "fr");
shouldBe(new Intl.DurationFormat("fre").resolvedOptions().locale, "fr");
shouldBe(Intl.NumberFormat.supportedLocalesOf(["fre", "sh", "en-UK"]).join(), "fr,sr-Latn,en-GB");
shouldBe((1234.5).toLocaleString("fre"), (1234.5).toLocaleString("fr"));
shouldBe(new Date(0).toLocaleDateString("fre", { timeZone: "UTC", dateStyle: "full" }), new Date(0).toLocaleDateString("fr", { timeZone: "UTC", dateStyle: "full" }));
shouldBe("a".localeCompare("b", "fre"), "a".localeCompare("b", "fr"));

// An ID that is known to have no alias reads no alias table (isKnownToBeFreeOfAliases() in
// runtime/IntlLocaleAliases.cpp). A keyword sends the same ID to the tables, and both must agree. The two lists
// are the ones of that function: keep them in step.
{
    const viaTables = "-u-nu-latn";
    const check = tag => shouldBe(Intl.getCanonicalLocales(tag)[0] + viaTables, Intl.getCanonicalLocales(tag + viaTables)[0]);
    const letters = "abcdefghijklmnopqrstuvwxyz";
    for (const first of letters) {
        for (const second of letters) {
            check(first + second);
            for (const language of ["en", "de", "und"])
                check(language + "-" + (first + second).toUpperCase());
        }
    }
    for (const script of ["Arab", "Cyrl", "Deva", "Hans", "Hant", "Latn", "Qaai", "Zinh", "Grek"]) {
        for (const tag of ["en-" + script, "en-" + script + "-US", "en-" + script + "-SU", "sh-" + script, "sh-" + script + "-YU"])
            check(tag);
    }
    const languagesWithoutAlias = (
        "aa ab ae af ak am an ar as av ay az ba be bg bi bm bn bo br bs ca ce ch co cr " +
        "cs cu cv cy da de dv dz ee el en eo es et eu fa ff fi fj fo fr fy ga gd gl gn " +
        "gu gv ha he hi ho hr ht hu hy hz ia id ie ig ii ik io is it iu ja jv ka kg ki " +
        "kj kk kl km kn ko kr ks ku kv kw ky la lb lg li ln lo lt lu lv mg mh mi mk ml " +
        "mn mr ms mt my na nb nd ne ng nl nn no nr nv ny oc oj om or os pa pi pl ps pt " +
        "qu rm rn ro ru rw sa sc sd se sg si sk sl sm sn so sq sr ss st su sv sw ta te " +
        "tg th ti tk tn to tr ts tt ty ug uk ur uz ve vi vo wa wo xh yi yo za zh zu").split(" ");
    const regionsWithoutAlias = (
        "AD AE AF AG AI AL AM AO AQ AR AS AT AU AW AX AZ BA BB BD BE BF BG BH BI BJ BL " +
        "BM BN BO BQ BR BS BT BV BW BY BZ CA CC CD CF CG CH CI CK CL CM CN CO CQ CR CU " +
        "CV CW CX CY CZ DE DG DJ DK DM DO DZ EA EC EE EG EH ER ES ET FI FJ FK FM FO FR " +
        "GA GB GD GE GF GG GH GI GL GM GN GP GQ GR GS GT GU GW GY HK HM HN HR HT HU IC " +
        "ID IE IL IM IN IO IQ IR IS IT JE JM JO JP KE KG KH KI KM KN KP KR KW KY KZ LA " +
        "LB LC LI LK LR LS LT LU LV LY MA MC MD ME MF MG MH MK ML MM MN MO MP MQ MR MS " +
        "MT MU MV MW MX MY MZ NA NC NE NF NG NI NL NO NP NR NU NZ OM PA PE PF PG PH PK " +
        "PL PM PN PR PS PT PW PY QA RE RO RS RU RW SA SB SC SD SE SG SH SI SJ SK SL SM " +
        "SN SO SR SS ST SV SX SY SZ TC TD TF TG TH TJ TK TL TM TN TO TR TT TV TW TZ UA " +
        "UG UM US UY UZ VA VC VE VG VI VN VU WF WS XK YE YT ZA ZM ZW").split(" ");
    for (const language of languagesWithoutAlias) {
        for (const region of regionsWithoutAlias)
            check(language + "-" + region);
    }
}

// A tag that ICU has no room for is refused as before.
{
    const variants = Array.from({ length: 26 }, (unused, index) => "variant" + String.fromCharCode(97 + index));
    const oversized = "fre-Latn-UK-" + variants.join("-");
    shouldThrow(() => Intl.getCanonicalLocales(oversized), RangeError);
    shouldThrow(() => new Intl.Locale(oversized), TypeError);
}
