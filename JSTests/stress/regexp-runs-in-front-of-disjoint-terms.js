//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// A run in front of terms that cannot take any of its characters gives nothing back. The answers stay what they are, also where a character of the run could be taken after all.

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: ${JSON.stringify(actual)} instead of ${JSON.stringify(expected)}`);
}

for (const [regExp, subject, expected] of [
    // Nothing is given back.
    [/(\w+)\s*=\s*(\w*);/, "a line name = value;", [7, "name = value;", "name", "value"]],
    [/(\w+)\s*=/, "name", null],
    [/(\w+)\s*(?:=|:)(\w)/, "ab ab:c", [3, "ab:c", "ab", "c"]],
    [/(?:(a+)|b)\s*;/, "aaab;", [3, "b;", undefined]],
    [/(a+)b*c*;/, "aab aacc;", [4, "aacc;", "aa"]],
    [/\d+$/, "12a34", [3, "34"]],
    [/(\s+)$/, "a  b \n", [4, " \n", " \n"]],
    [/[^\n]*\n/, "abc\nd", [0, "abc\n"]],
    [/[^,;]*[,;]/, "ab;c", [0, "ab;"]],
    // A term behind the run takes some of its characters.
    [/(\w+)\s*a/, "bbaa", [0, "bbaa", "bba"]],
    [/(\w+)\s*[=1]/, "ab1", [0, "ab1", "ab"]],
    [/(\w+)[\s_]*=?_/, "ab__", [0, "ab__", "ab_"]],
    [/(\w+)(?:=|b)/, "abb", [0, "abb", "ab"]],
    [/(\w+)(?:=)?b/, "abb", [0, "abb", "ab"]],
    [/(\w+)(?:\s*=)*b/, "abb", [0, "abb", "ab"]],
    [/(\w+)\s*(?=b)/, "abb", [0, "ab", "ab"]],
    [/(\w+)\s*(?!$)/, "abb", [0, "ab", "ab"]],
    [/(\w+)\s*\b/, "abb", [0, "abb", "abb"]],
    [/(\w+)\s*\B/, "abb", [0, "ab", "ab"]],
    [/(a+)\s*\1/, "aaaa", [0, "aaaa", "aa"]],
    [/([^,]*)[^;]/, "ab", [0, "ab", "a"]],
    [/([^ab]*)[cd]/, "cdc", [0, "cdc", "cd"]],
    [/(a*)$/m, "aa\naab", [0, "aa", "aa"]],
    [/(?:(\w+)\s*)+b/, "ab bb", [0, "ab bb", "b"]],
    [/(?:(\w+)\s*){2}=/, "ab=", [0, "ab=", "b"]],
    // Cases.
    [/(a+)\s*A/i, "aaa", [0, "aaa", "aa"]],
    [/(A+)\s*[a]/i, "aaa", [0, "aaa", "aa"]],
    [/([a-z]+)\s*K/i, "abk", [0, "abk", "ab"]],
    [/([K]+)\s*k/iu, "Kk", [0, "Kk", "K"]],
    [/(k+)\s*K/iu, "kk", [0, "kk", "k"]],
    [/(ſ+)\s*S/iu, "ss", [0, "ss", "s"]],
    [/(\xe9+)\s*\xc9/i, "\xe9\xe9", [0, "\xe9\xe9", "\xe9"]],
    [/(\w+)\s*(?i:B)/, "abb", [0, "abb", "ab"]],
    // Code points and sets.
    [/(\u{1f600}+)\s*;/u, "\u{1f600}\u{1f600};", [0, "\u{1f600}\u{1f600};", "\u{1f600}\u{1f600}"]],
    [/([\u{1f600}-\u{1f610}]+)\s*\u{1f601}/u, "\u{1f600}\u{1f601}", [0, "\u{1f600}\u{1f601}", "\u{1f600}"]],
    [/([\ud83d\ude00]+)\s*\ude00/, "\u{1f600}\ude00", [0, "\u{1f600}\ude00", "\u{1f600}"]],
    [/([^a]+)\s*\ude00/u, "\u{1f600}\ude00", [0, "\u{1f600}\ude00", "\u{1f600}"]],
    [/([\w--\d]+)\s*\d/v, "ab1", [0, "ab1", "ab"]],
    [/([\w&&[^b]]+)\s*b/v, "aab", [0, "aab", "aa"]],
    [/([\q{ab|c}]+)\s*b/v, "abcb", [0, "abcb", "abc"]],
    [/([\q{ab|a}]+)\s*b/v, "ab", [0, "ab", "a"]],
    // Lookbehind.
    [/(?<=(\w+)\s*=)x/, "ab =x", [4, "x", "ab"]],
    [/(?<=(\w*)b)x/, "abbx", [3, "x", "ab"]],
    [/(?<=a(\s*)(\w+))x/, "a bbx", [4, "x", " ", "bb"]],
    [/(?<=[=;]+$)/, "a=", [2, ""]],
    [/(?<=([=;]+)$)/, "a==", [3, "", "=="]],
    [/(?<=[=;]{2,}$)/, "a=;", [3, ""]],
    [/(?<=[^a]+$)/i, "ab", [2, ""]],
    [/(?<![=;]+$)$/, "a=", null],
    [/(?<![^a]+$)$/u, "ab", null],
    [/(?<=(?:[=;]+|a)$)/, "b;", [2, ""]],
    [/(?<=(?:([=;]+)b*)c)x/, "a=;cx", [4, "x", "=;"]],
    [/(?<=([=;]+)[ab]+)x/, "c=;abx", [5, "x", "=;"]],
    [/(?<=([=;]+)[ab]*c)x/, "c=;cx", [4, "x", "=;"]],
    [/(?<=(?=([=;]+)[ab]*c).*)x/, "=;cx", [3, "x", "=;"]],
    [/(?<=[\s_]+[ab]+?)A/iu, "K_AA", [3, "A"]],
    [/(?<=(?i:[=;]+$))/, "1\n1a=", [5, ""]],
    [/\W+[^a-z][^\n]+?(?<![^a-z]+$)[a-z]?/, "_k;_;", null],
]) {
    const exec = regExp => {
        const match = regExp.exec(subject);
        return match && [match.index, ...match];
    };
    for (let i = 0; i < 3; ++i)
        shouldBe(exec(regExp), expected, regExp);
    shouldBe(regExp.test(subject), expected !== null, `${regExp} test()`);

    // From each place, and at each place alone.
    const global = new RegExp(regExp.source, regExp.flags + "g"), sticky = new RegExp(regExp.source, regExp.flags + "y");
    for (let start = 0; start <= subject.length; ++start) {
        sticky.lastIndex = start;
        const here = exec(sticky);
        shouldBe(sticky.lastIndex, here ? here[0] + here[1].length : 0, `${regExp} lastIndex`);
        let first = null;
        for (let place = start; place <= subject.length && !first; ++place) {
            sticky.lastIndex = place;
            first = exec(sticky);
        }
        global.lastIndex = start;
        shouldBe(exec(global), first, `${regExp} from ${start}`);
    }
}

// No run walks back from the end of each word.
shouldBe("word ".repeat(20000).match(/(\w+)\s*=/g), null, "words that are no names");
shouldBe(("word".repeat(20000) + " ").search(/^\w+\s*=/), -1, "a long word");
