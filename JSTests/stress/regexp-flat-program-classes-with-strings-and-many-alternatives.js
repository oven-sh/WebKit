//@ runDefault("--useRegExpJIT=0", "--validateRegExpFlatProgram=1")
//@ runDefault("--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault

// The parser makes alternatives of the strings in a class such as \p{RGI_Emoji} or [\q{..}], so a flat program runs a pattern that has one. A disjunction of three alternatives or more can have a table
// that says which of them can begin with a character from 256 up, and alternatives that begin with the same character are tried together, over the heads of those that begin with another one.
// The answers are those of a search written out by hand, which tries the alternatives in their order at every place.

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(what + ": expected " + expected + " but got " + actual);
}

const made = (source, flags) => new RegExp(source + String(Date.now()).slice(99), flags);

let seed = 7;
function random(limit) {
    seed = (Math.imul(seed, 1103515245) + 12345) >>> 0;
    return (seed >>> 8) % limit;
}

// In unicode mode no match begins inside a surrogate pair.
function firstWord(subject, words, isUnicode, from) {
    for (let at = from; at < subject.length; ++at) {
        if (isUnicode && at && /[\ud800-\udbff][\udc00-\udfff]/.test(subject.slice(at - 1, at + 1)))
            continue;
        for (const word of words) {
            if (subject.startsWith(word, at))
                return [at, word];
        }
    }
    return null;
}

function compareAllMatches(pattern, subject, words, what) {
    let from = 0;
    for (;;) {
        pattern.lastIndex = from;
        const match = pattern.exec(subject);
        const expected = firstWord(subject, words, pattern.unicode || pattern.unicodeSets, from);
        shouldBe(match ? match.index + ":" + match[0] : "none", expected ? expected[0] + ":" + expected[1] : "none", what + " from " + from);
        if (!match)
            return;
        from = match.index + match[0].length;
    }
}

// Words over a few characters, so that many begin alike.
const alphabets = [
    ["日", "本", "語", "東", "京"],
    ["a", "é", "ÿ", "Ā", "日"],
    ["\u{1f600}", "\u{1f44d}", "\u{1f3fd}", "\u{200d}", "a"],
    ["\u{1f600}", "→", "b", "\u{fe0f}", "1"],
];
for (const alphabet of alphabets) {
    const word = () => Array.from({ length: 1 + random(4) }, () => alphabet[random(alphabet.length)]).join("");
    for (const count of [3, 5, 24]) {
        const words = Array.from({ length: count }, word);
        const subject = Array.from({ length: 24 }, () => random(3) ? alphabet[random(alphabet.length)] : ["x", "字", "\u{1f680}", " "][random(4)]).join("");
        for (const flags of ["g", "gu", "gv"]) {
            const what = JSON.stringify([words.slice(0, 5), count, flags]);
            compareAllMatches(made(words.join("|"), flags), subject, words, what);
        }
        // The strings of a class are tried from the longest to the shortest.
        const singles = "[\\q{" + words.join("|") + "}字]";
        compareAllMatches(made(singles, "gv"), subject, [...words, "字"].sort((a, b) => [...b].length - [...a].length), "class of " + JSON.stringify(words.slice(0, 5)));
    }
}

// What follows such a class: the start of a match is looked for by several characters in a row, on subjects of 8 and of 16 bits, and the text that every match has is searched for.
const members = [
    [["ab", "cd"], ["c", "\u{1f600}"]],
    [["ab", "\u00e9a"], ["\u00e9", "\u00ff"]],
    [["日本", "a\u{1f44d}"], ["本", "a", "\u00e9"]],
    [["\u{1f44d}\u{1f3fd}", "ab"], ["\u{1f44d}", "\u{1f600}"]],
    [["ab", "日本"], []],
];
for (const [strings, singles] of members) {
    const source = "[\\q{" + strings.join("|") + "}" + singles.join("") + "]";
    const all = [...strings, ...singles];
    for (const rest of ["", "c", "xy", "日--", "-".repeat(6)]) {
        const words = all.map(member => member + rest);
        for (const others of [["x"], ["a", "b", "c", "é"], ["日", "本", "\u{1f600}", "\u{1f44d}", "\u{1f3fd}"]]) {
            const pieces = [...all, ...words, ...others, ...others, "c", "y"];
            for (const length of [5, 60]) {
                const subject = Array.from({ length }, () => pieces[random(pieces.length)]).join("");
                compareAllMatches(made(source + rest, "gv"), subject, words, JSON.stringify([source, rest, subject]));
                compareAllMatches(made("(?:" + source + rest + "|zz|é!)", "gv"), subject + "zzé!", [...words, "zz", "é!"], JSON.stringify(["one of three", source, rest, subject]));
            }
        }
        shouldBe("no such th1ng ".repeat(30).search(made(source + rest + "#", "v")), -1, source + " that is not there");
        shouldBe("日 ".repeat(99).concat(all[0], rest, "#").search(made(source + rest + "#", "v")), 198, source + " at the end");
    }
}
// More ranges than a table can have, next to many strings.
shouldBe(String("東京한大阪x1那覇é".match(made("[\\p{L}\\q{" + ["東京", "大阪", "京都", "奈良", "神戸", "札幌", "仙台", "福岡", "那覇", "広島", "岡山", "高松", "松山", "長崎", "熊本", "宮崎", "金沢", "新潟"].join("|") + "}]", "gv"))), "東京,한,大阪,x,那覇,é", "letters and towns");

// Alternatives of which it is not known what they begin with, that may take nothing, or that begin with a range.
const kanji = ["東京", "大阪", "京都", "奈良", "神戸", "名古屋", "札幌", "仙台", "東北"];
const mixed = [
    ["(?:" + kanji.join("|") + "|)x", "東京x京都 x", "東京x,x"],
    ["(" + kanji.join("|") + ")\\1", "東京京都京都大阪", "京都京都"],
    ["(大)?(?:" + kanji.join("|") + "|\\1阪)", "大東京大大阪", "大東京,大大阪"],
    ["(?:" + kanji.join("|") + "|[一-龠]x|(?=福)..)", "福岡山x仙台", "福岡,山x,仙台"],
    ["(?:" + kanji.join("|") + "|[^東]|(?<=東).)", "東西東北", "西,東北"],
    ["(?:(?=東).|" + kanji.join("|") + ")", "東京大阪", "東,大阪"],
    ["(?:東+|" + kanji.join("|") + ")", "東東京都東", "東東,京都,東"],
    ["(?:" + kanji.join("|") + ")+$", "東京 大阪京都", "大阪京都"],
    ["(?:東京|大阪|東+!|[ぁ-ん]x|[い-お]y)", "東東!うy東京かx", "東東!,うy,東京,かx"],
    ["(?:東?|" + kanji.join("|") + ")!", "東京!東!", "東京!,東!"],
    ["\\b(?:" + kanji.join("|") + "|abc|abd)\\b", "東京 abd a大阪b", "abd,大阪"],
    ["(?:" + kanji.join("|") + "|ſ|k)", "Kſ東北", "ſ,東北"],
];
for (const [source, subject, expected] of mixed) {
    for (const flags of ["g", "gu", "gv"])
        shouldBe(String(subject.match(made(source, flags))), expected, source + " with " + flags);
}
shouldBe(String("Kſ東北".match(made("(?:" + kanji.join("|") + "|s|k)", "giu"))), "K,ſ,東北", "other cases");
// With the i flag, words are still told apart by a first character that has no other case, and not by one that has another: the first of two such words wins.
shouldBe(String("東京都Ωb 東京駅ωa".match(made("東京都ω|" + kanji.join("|") + "|Ωa|東京駅|ωb|ωa|Ωb", "gi"))), "東京都Ω,東京,ωa", "words with the i flag");

// Of sixteen alternatives, the table can have one of which it is not known what it begins with.
const towns = ["東京", "大阪", "京都", "奈良", "神戸", "札幌", "仙台", "福岡", "那覇", "広島", "岡山", "高松", "松山", "長崎", "熊本", "宮崎", "金沢", "新潟"];
const manyMixed = [
    ["(?:" + towns.join("|") + "|)x", "東京x那覇 x広島x", "東京x,x,広島x"],
    ["(" + towns.slice(0, 9).join("|") + "||" + towns.slice(9).join("|") + ")x", "東京x広島x", "東京x,広島x"],
    ["(大)?(?:" + towns.join("|") + "|\\1阪)", "大東京大大阪広島", "大東京,大大阪,広島"],
    ["(?:(?=東).|" + towns.join("|") + ")", "東京大阪", "東,大阪"],
    ["(?:" + towns.join("|") + "|(?:東|広)+)$", "東京東広", "東広"],
    ["(?:[^東]|" + towns.join("|") + ")", "東京大東", "東京,大"],
];
for (const [source, subject, expected] of manyMixed) {
    for (const flags of ["g", "gu", "gv"])
        shouldBe(String(subject.match(made(source, flags))), expected, source + " with " + flags);
}

// So many steps back that the search starts over with a table of failed searches.
for (const flags of ["", "u"]) {
    const pattern = made("^(?:" + towns.join("|") + "|東|京|東京東|大|阪大?)+$", flags);
    shouldBe(pattern.test("東京大阪".repeat(6)), true, "a long list of towns");
    shouldBe(pattern.test("東京大阪".repeat(6) + "x"), false, "a long list of towns and a letter");
}

// Alternatives that can begin with most characters, and more ranges than a table can have. Both are tried one after the other.
const negated = Array.from("零壱弐参四五六七八", (character, i) => "[^" + String.fromCharCode(97 + i) + "]" + character);
shouldBe(String("東零a零b零 八八".match(made(negated.join("|"), "g"))), "東零,b零, 八", "alternatives that can begin with most characters");
const large = Array.from({ length: 40 }, (_, i) => "[\\p{L}" + i % 10 + "]" + i).join("|");
shouldBe(String("東京 a日39大阪".match(made("(?:a(?:" + large + "))?(?:" + kanji.join("|") + ")", "gu"))), "東京,a日39大阪", "a large disjunction before a small one");

// Half of a pair, with and without unicode mode.
const halves = kanji.join("|") + "|\\ud83d|\\ud83d\\ude00|\\ude00";
shouldBe("😀".match(made(halves, "g")).length, 2, "halves");
shouldBe("😀".match(made(halves, "gu")).length, 1, "a pair");
shouldBe("\ud83d東\ud83d".match(made(halves, "gu")).length, 2, "lone halves");

// A program that decodes no pairs takes neither half of one, and one that does has nothing to take inside a pair.
shouldBe("\u{1f600}東京\u{1f600}".match(made(kanji.join("|"), "gu")).length, 1, "words between pairs");
shouldBe("\u{20bb7}".repeat(40).search(made("\\p{RGI_Emoji}+!", "v")), -1, "pairs that are no emoji");
shouldBe("\u{20bb7}\u{1f600}\u{1f600}!".search(made("(\\p{RGI_Emoji})\\1!", "v")), 2, "a pair behind one that is no emoji");

const emoji = "a \u{1f600} 1 1️⃣ \u{1f44d}\u{1f3fd} \u{1f468}‍\u{1f469}‍\u{1f467} \u{1f1ef}\u{1f1f5}\u{1f1ef} © ©️ 日本";
shouldBe(String(emoji.match(made("\\p{RGI_Emoji}", "gv"))), "\u{1f600},1️⃣,\u{1f44d}\u{1f3fd},\u{1f468}‍\u{1f469}‍\u{1f467},\u{1f1ef}\u{1f1f5},©️", "emoji");
shouldBe(emoji.replace(made("\\p{RGI_Emoji}+|\\s+", "gv"), ""), "a1\u{1f1ef}©日本", "emoji and spaces");
shouldBe(made("^\\p{RGI_Emoji}+$", "v").test("\u{1f600}\u{1f44d}\u{1f3fd}".repeat(30)), true, "nothing but emoji");
// The skin tone is an emoji by itself too, so the bytecode takes exponential time on a longer subject.
shouldBe(made("^\\p{RGI_Emoji}+$", "v").test("\u{1f600}\u{1f44d}\u{1f3fd}".repeat(5) + "a"), false, "emoji and a letter");
shouldBe("has up this 日本 ".repeat(40).search(made("\\p{RGI_Emoji}", "v")), -1, "no emoji");
shouldBe("a\u{1f600}!".search(made("(?<=\\p{RGI_Emoji})!", "v")), 3, "emoji in a lookbehind");
shouldBe("a\u{1f1ef}\u{1f1f5}!".search(made("(?<=\\p{RGI_Emoji_Flag_Sequence})!", "v")), 5, "flags in a lookbehind");
shouldBe("ab!cd!".replace(made("(?<=[\\q{ab|xy}])!", "gv"), ""), "abcd!", "a class of strings alone in a lookbehind");
shouldBe(String(emoji.match(made("\\p{RGI_Emoji}", "giv"))), String(emoji.match(made("\\p{RGI_Emoji}", "gv"))), "emoji with the i flag");
shouldBe(made("^[\\d\\q{ab|4️⃣}]+$", "v").exec("12ab4️⃣4")[0].length, 8, "digits and strings");
shouldBe(made("^[[\\s\\S]\\q{ab|cd}]*z$", "v").test("abcdz".repeat(30)), true, "any character and strings");
