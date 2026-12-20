//@ runDefault
//@ runDefault("--useRegExpJIT=0")
//@ runDefault("--useRegExpJIT=0", "--validateRegExpFlatProgram=1")
//@ runDefault("--useRegExpImageMode=1")
// Source/JavaScriptCore/ucd is of Unicode 18.0.0. Here is what that version added, as regular expressions see it:
// properties, scripts, sequences of emoji, and case folding with and without the u flag.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

function shouldThrow(run, message) {
    let threw = false;
    try {
        run();
    } catch {
        threw = true;
    }
    shouldBe(threw, true, message);
}

const hex = string => [...string].map(character => "U+" + character.codePointAt(0).toString(16).toUpperCase().padStart(4, "0")).join(" ");
// \u{...} is an escape with the u or v flag alone, and these characters of one code unit are also tried without.
const escaped = string => [...string].map(character => character.length === 1 ? "\\u" + character.charCodeAt(0).toString(16).padStart(4, "0") : `\\u{${character.codePointAt(0).toString(16)}}`).join("");

// U+A7DD LATIN CAPITAL LETTER CLOSED OMEGA is new, and U+0277 has had no capital before.
for (const property of ["Lu", "L", "LC", "Assigned", "Uppercase", "Cased", "Alphabetic", "ID_Start", "ID_Continue", "XID_Start", "Changes_When_Lowercased", "Changes_When_Casefolded", "Script=Latin", "scx=Latn"])
    shouldBe(new RegExp(`^\\p{${property}}$`, "u").test("\u{A7DD}"), true, `\\p{${property}} on U+A7DD`);
for (const property of ["Cn", "Ll", "Lowercase", "Changes_When_Uppercased"])
    shouldBe(new RegExp(`^\\p{${property}}$`, "u").test("\u{A7DD}"), false, `\\p{${property}} on U+A7DD`);
shouldBe(/^\p{Changes_When_Uppercased}$/u.test("\u0277"), true, "\\p{Changes_When_Uppercased} on U+0277");
shouldBe(/^\P{Cn}$/v.test("\u{A7DD}"), true, "\\P{Cn} on U+A7DD");
shouldBe(/^[\p{Lu}--\p{ASCII}]$/v.test("\u{A7DD}"), true, "[\\p{Lu}--\\p{ASCII}] on U+A7DD");
shouldBe(/^[^\p{Lu}]$/u.test("\u{A7DD}"), false, "[^\\p{Lu}] on U+A7DD");
shouldBe(new RegExp("(?<\\u{A7DD}>.)\\k<\\u{A7DD}>", "u").exec("aa").groups["\u{A7DD}"], "a", "a group named U+A7DD");

// The scripts that are new, by name and by alias, with the first character of each and the one before it.
for (const [names, character, other] of [
    [["Seal"], "\u{3D000}", "\u{3CFFF}"],
    [["Jurchen", "Jurc"], "\u{18E00}", "\u{18DFF}"],
    [["Proto_Cuneiform", "Pcun"], "\u{125A8}", "\u{125A7}"],
]) {
    for (const name of names) {
        for (const property of ["Script", "sc", "Script_Extensions", "scx"]) {
            const regExp = new RegExp(`^\\p{${property}=${name}}$`, "u");
            shouldBe(regExp.test(character), true, `\\p{${property}=${name}} on ${hex(character)}`);
            // Script_Extensions has more: the numeric signs in front of U+125A8 are of Cuneiform and of Proto_Cuneiform.
            if (property === "Script" || property === "sc")
                shouldBe(regExp.test(other), false, `\\p{${property}=${name}} on ${hex(other)}`);
            shouldBe(regExp.test("a"), false, `\\p{${property}=${name}} on a`);
        }
    }
    shouldBe(/^\p{Lo}$|^\p{Nl}$/u.test(character), true, `${hex(character)} is assigned`);
}
shouldThrow(() => new RegExp("\\p{Script=Seals}", "u"), "\\p{Script=Seals}");

// Emoji. U+1F6D9 LIGHTHOUSE was reserved, and so was U+1F1AE, which has lost Extended_Pictographic.
shouldBe(/^\p{Emoji}$/u.test("\u{1F6D9}"), true, "\\p{Emoji} on U+1F6D9");
shouldBe(/^\p{Emoji_Presentation}$/u.test("\u{1FAEB}"), true, "\\p{Emoji_Presentation} on U+1FAEB");
shouldBe(/^\p{Emoji_Modifier_Base}$/u.test("\u{1FAF9}"), true, "\\p{Emoji_Modifier_Base} on U+1FAF9");
shouldBe(/^\p{Extended_Pictographic}$/u.test("\u{1F6D9}"), true, "\\p{Extended_Pictographic} on U+1F6D9");
shouldBe(/^\p{Extended_Pictographic}$/u.test("\u{1F1AE}"), false, "\\p{Extended_Pictographic} on U+1F1AE");
shouldBe(/^\p{Extended_Pictographic}$/u.test("\u{1F1AF}"), true, "\\p{Extended_Pictographic} on U+1F1AF");
shouldBe(/^\p{Basic_Emoji}$/v.test("\u{1FACC}"), true, "\\p{Basic_Emoji} on U+1FACC");
shouldBe(/^\p{RGI_Emoji}$/v.test("\u{1FADD}"), true, "\\p{RGI_Emoji} on U+1FADD");
shouldBe(/^\p{RGI_Emoji_Modifier_Sequence}$/v.test("\u{1FAF9}\u{1F3FD}"), true, "\\p{RGI_Emoji_Modifier_Sequence} on U+1FAF9 U+1F3FD");
shouldBe(/^\p{RGI_Emoji}$/v.test("\u{1FAFA}\u{1F3FF}"), true, "\\p{RGI_Emoji} on U+1FAFA U+1F3FF");
shouldBe("\u{1FAF9}\u{1F3FB}".match(/\p{RGI_Emoji}/v)[0].length, 4, "\\p{RGI_Emoji} takes the whole of U+1FAF9 U+1F3FB");

// The pairs of one code unit. Without the u flag a pair is one when toUpperCase() maps one to the other, and these are.
const pairsInBMP = [["\u0277", "\uA7DD"], ["\u027C", "\uA7E2"], ["\uAB4B", "\uAB6C"], ["\uAB4C", "\uAB6D"]];
// The pairs of two code units: of the capitals of Latin Extended-G. Without the u flag there is no such pair.
const pairsAboveBMP = [0x1DF40, 0x1DF48, 0x1DF4A, 0x1DF4D, 0x1DF51, 0x1DF68, 0x1DF6A, 0x1DF6C, 0x1DF6E, 0x1DF72, 0x1DF74, 0x1DF76, 0x1DF78, 0x1DF7A, 0x1DF7C, 0x1DF7E]
    .map(capital => [String.fromCodePoint(capital + 1), String.fromCodePoint(capital)]);

const patternsOf = character => {
    const c = escaped(character);
    return [c, `[${c}]`, `[${c}-${c}]`, `[\\d${c}]`, `(?![^${c}])[^]`, `(?:${c}|\\d)`, `(?<=^)${c}(?=$)`, `(?:${c}(?<=${c}))`];
};
const checkPair = (lower, upper, flags, expected) => {
    for (const [character, other] of [[lower, upper], [upper, lower]]) {
        for (const pattern of patternsOf(character)) {
            const regExp = new RegExp(`^${pattern}$`, flags);
            shouldBe(regExp.test(other), expected, `/^${pattern}$/${flags} on ${hex(other)}`);
            shouldBe(regExp.test(character), true, `/^${pattern}$/${flags} on ${hex(character)}`);
        }
        const unicode = flags.replace("i", "");
        const modifier = new RegExp(`^(?i:${escaped(character)})${escaped(character)}$`, unicode);
        shouldBe(modifier.test(other + character), expected, `${modifier} on ${hex(other + character)}`);
        shouldBe(modifier.test(character + other), false, `${modifier} on ${hex(character + other)}`);
        shouldBe(new RegExp(`[^${escaped(character)}]`, flags).test(other), !expected, `/[^${escaped(character)}]/${flags} on ${hex(other)}`);
        // A back reference compares two characters of the subject.
        for (const pattern of ["^(.)\\1$", "^(.)\\1{2}$", "^(.)\\1+$", "^(.)\\1*?$", "^(?<a>.)\\k<a>$", "(?<=\\1(.))$", "^(?:(.)\\1)+$"]) {
            const subject = pattern.includes("{2}") ? character + other + other : character + other;
            shouldBe(new RegExp(pattern, flags + "s").test(subject), expected, `/${pattern}/${flags}s on ${hex(subject)}`);
        }
        shouldBe((other + character + other).replace(new RegExp(escaped(character), "g" + flags), "-"), expected ? "---" : `${other}-${other}`, `replace of ${hex(character)} with g${flags}`);
    }
};
for (const [lower, upper] of pairsInBMP) {
    shouldBe(lower.toUpperCase(), upper, `toUpperCase() of ${hex(lower)}`);
    for (const flags of ["i", "iu", "iv"])
        checkPair(lower, upper, flags, true);
}
for (const [lower, upper] of pairsAboveBMP) {
    shouldBe(lower.toUpperCase(), upper, `toUpperCase() of ${hex(lower)}`);
    for (const flags of ["iu", "iv"])
        checkPair(lower, upper, flags, true);
    shouldBe(new RegExp(`^${lower}$`, "i").test(upper), false, `${hex(lower)} with i`);
    shouldBe(new RegExp(`^[${lower}]$`, "i").test(upper), false, `[${hex(lower)}] with i`);
    shouldBe(new RegExp(`^(..)\\1$`, "i").test(lower + upper), false, `a back reference to ${hex(lower)} with i`);
}
// The neighbours of those pairs are no pairs.
for (const [one, other] of [["\u0276", "\uA7DC"], ["\u0278", "\uA7DE"], ["\uAB4D", "\uAB6E"], ["\u{1DF42}", "\u{1DF43}"], ["\u{1DF4B}", "\u{1DF4C}"], ["\u{1DF4C}", "\u{1DF4D}"], ["\u{1DF4F}", "\u{1DF50}"], ["\u{1DF7F}", "\u{1DF80}"]]) {
    for (const flags of ["iu", "iv"]) {
        shouldBe(new RegExp(`^${one}$`, flags).test(other), false, `${hex(one)} and ${hex(other)} with ${flags}`);
        shouldBe(new RegExp(`^[${other}]$`, flags).test(one), false, `[${hex(other)}] and ${hex(one)} with ${flags}`);
        shouldBe(new RegExp(`^(.)\\1$`, flags).test(one + other), false, `a back reference to ${hex(one)} on ${hex(other)} with ${flags}`);
    }
}

// U+1DF95 LATIN SMALL LIGATURE LONG S WITH DESCENDER S folds to U+00DF, as U+1E9E does: the first simple case folding
// between a character of one code unit and a character of two.
const sharpS = ["\u00DF", "\u1E9E", "\u{1DF95}"];
for (const flags of ["iu", "iv"]) {
    for (const character of sharpS) {
        for (const pattern of patternsOf(character)) {
            const regExp = new RegExp(`^${pattern}$`, flags);
            for (const other of sharpS)
                shouldBe(regExp.test(other), true, `/^${pattern}$/${flags} on ${hex(other)}`);
            for (const other of ["s", "ss", "\u00DE", "\u{1DF94}", "\u{1DF96}", "\uD837", "\uDF95"])
                shouldBe(regExp.test(other), false, `/^${pattern}$/${flags} on ${hex(other)}`);
        }
        shouldBe(new RegExp(`[^${escaped(character)}]`, flags).test(sharpS.join("")), false, `/[^${escaped(character)}]/${flags}`);
        shouldBe(sharpS.join("").replace(new RegExp(escaped(character), "g" + flags), "-"), "---", `replace of ${hex(character)} with g${flags}`);
        shouldBe(new RegExp(`^(?:${escaped(character)}){3}$`, flags).test(sharpS.join("")), true, `/(?:${escaped(character)}){3}/${flags}`);
        shouldBe(new RegExp(`(?<=${escaped(character)}{3})$`, flags).test(sharpS.join("")), true, `/(?<=${escaped(character)}{3})$/${flags}`);
    }
    // A range that holds one of them holds the others too.
    for (const [range, inRange] of [["\\u00DE-\\u00E0", true], ["\\u1E9D-\\u1E9F", true], ["\\u{1DF94}-\\u{1DF96}", true], ["\\u0000-\\u{10FFFF}", true], ["\\u00E0-\\u1E9D", false], ["\\u{1DF96}-\\u{1DFFF}", false]]) {
        for (const character of sharpS) {
            shouldBe(new RegExp(`^[${range}]$`, flags).test(character), inRange, `/^[${range}]$/${flags} on ${hex(character)}`);
            shouldBe(new RegExp(`^[^${range}]$`, flags).test(character), !inRange, `/^[^${range}]$/${flags} on ${hex(character)}`);
        }
        // U+DF95 is the low half of U+1DF95, and no character of the class.
        shouldBe(new RegExp(`^[${range}]$`, flags).test("\uDF95"), range.includes("10FFFF"), `/^[${range}]$/${flags} on U+DF95`);
    }
}
// Without the u flag U+1DF95 is two code units, and U+00DF is the same as nothing else: its capital is two characters.
shouldBe(/^\u00DF$/i.test("\u1E9E"), false, "U+00DF and U+1E9E with i");
shouldBe(/^[\u00DF]$/i.test("\u{1DF95}"), false, "U+00DF and U+1DF95 with i");
shouldBe(/^[\u00DE-\u00E0]+$/i.test("\u{1DF95}"), false, "a range with U+00DF and U+1DF95 with i");

// A back reference takes as many code units as its group has captured. So it takes U+1E9E for U+00DF, and not U+1DF95
// for either, nor either for U+1DF95: the subject would have one code unit more or less than the capture. By the
// specification all three are the same there (BackreferenceMatcher compares characters, not code units). V8 compares as
// many code units as the capture has too (RegExpMacroAssembler::CaseInsensitiveCompareUnicode). BUN-TEST-DIFFERENCES.md, A16.
for (const flags of ["iu", "iv"]) {
    // First, what reads past the end of the subject if a match ends between the two code units of U+1DF95: the next
    // search begins in front of that end, at the start of the character.
    shouldBe("\u00DF\u{1DF95}\u{1DF95}".split(new RegExp("(.)\\1", flags)).join("|"), "\u00DF|\u{1DF95}|", `split of U+00DF U+1DF95 U+1DF95 with ${flags}`);
    shouldBe("\u00DF\u{1DF95}\u{1DF95}".replace(new RegExp("(.)\\1", "g" + flags), "-"), "\u00DF-", `replace in U+00DF U+1DF95 U+1DF95 with ${flags}`);
    shouldBe(new RegExp("^(.)\\1$", flags).test("\u00DF\u1E9E"), true, `a back reference to U+00DF on U+1E9E with ${flags}`);
    shouldBe(new RegExp("^(.)\\1$", flags).test("\u1E9E\u00DF"), true, `a back reference to U+1E9E on U+00DF with ${flags}`);
    shouldBe(new RegExp("^(.)\\1$", flags).test("\u{1DF95}\u{1DF95}"), true, `a back reference to U+1DF95 on itself with ${flags}`);
    // Two characters of two code units each: the whole of both is taken.
    shouldBe(new RegExp("(.)\\1", flags).exec("\u{10400}\u{10428}")[0].length, 4, `a back reference to U+10400 on U+10428 with ${flags}`);
    shouldBe(new RegExp("(.)\\1", flags).exec("\u{1DF41}\u{1DF40}")[0].length, 4, `a back reference to U+1DF41 on U+1DF40 with ${flags}`);
    for (const [captured, other] of [["\u00DF", "\u{1DF95}"], ["\u1E9E", "\u{1DF95}"], ["\u{1DF95}", "\u00DF"], ["\u{1DF95}", "\u1E9E"]]) {
        for (const pattern of ["^(.)\\1$", "^(.)\\1", "(.)\\1", "^(.)\\1+$", "^(.)\\1+?$", "^(.)\\1{2}", "^(?<a>.)\\k<a>", "(?:(?<a>\u00DF)|(?<a>.))\\k<a>", "(.)(?i:\\1)", "(?<=\\1(.))$", "(?<=\\1{2}(.))$", "^(?:(.)\\1)+$"]) {
            for (const subject of [captured + other, captured + other + captured, captured + other + "x"]) {
                // (?i:) is the i flag of what it holds.
                const ownFlags = pattern.includes("(?i:") ? flags.replace("i", "") : flags;
                shouldBe(new RegExp(pattern, ownFlags).exec(subject), null, `/${pattern}/${ownFlags} on ${hex(subject)}`);
            }
        }
        // What is optional takes nothing, and no match ends between the two code units of U+1DF95.
        for (const [pattern, subject, expected] of [
            ["^(.)\\1?", captured + other, captured],
            ["^(.)\\1*", captured + captured + other, captured + captured],
            ["^(.)\\1*?(?=.$)", captured + captured + other, captured + captured],
            ["^(.)\\1{0,2}", captured + other + captured, captured],
            ["(?<=(.)\\1?)$", other + captured, ""],
        ]) {
            const match = new RegExp(pattern, flags).exec(subject);
            shouldBe(match[0], expected, `/${pattern}/${flags} on ${hex(subject)}`);
            shouldBe(match[1], captured, `the group of /${pattern}/${flags} on ${hex(subject)}`);
        }
        // Every match is one whole character, so is every piece between two of them.
        const subject = captured + other + captured + other;
        const global = new RegExp("(.)\\1?", "g" + flags);
        const first = global.exec(subject);
        shouldBe(first.index, 0, `the index of ${global} on ${hex(subject)}`);
        shouldBe(first[0], captured, `the match of ${global} on ${hex(subject)}`);
        shouldBe(global.lastIndex, captured.length, `lastIndex of ${global} on ${hex(subject)}`);
        shouldBe([...subject.matchAll(new RegExp("(.)\\1?", "g" + flags))].map(match => match[0]).join("|"), [captured, other, captured, other].join("|"), `matchAll of ${global} on ${hex(subject)}`);
        shouldBe(subject.replace(new RegExp("(.)\\1?", "g" + flags), "<$&>"), `<${captured}><${other}><${captured}><${other}>`, `replace of ${global} on ${hex(subject)}`);
        shouldBe(subject.split(new RegExp("(.)\\1?", flags)).join("|"), ["", captured, "", other, "", captured, "", other, ""].join("|"), `split of ${hex(subject)} at every character with ${flags}`);
        shouldBe(subject.split(new RegExp("(.)\\1", flags)).join("|"), subject, `split of ${hex(subject)} at a doubled character with ${flags}`);
    }
}
