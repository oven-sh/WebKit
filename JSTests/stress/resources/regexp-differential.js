// Compares RegExp with a transcription of the matcher of ECMA-262 (22.2.2), on random patterns.
// For a long run: jsc <options> regexp-differential.js -e 'print(JSON.stringify(compareRegExpWithSpecification(1, 1e5)))'

function compareRegExpWithSpecification(firstSeed, patternCount, report = message => { throw new Error(message); }, { hasLargeCounts = false, prefix = "" } = { }) {
    let seed, groupCount, hasReferences, highestReference, groupsNamed, namesOnPath, isUnicode, atoms;
    function random(n) {
        seed = seed + 0x6d2b79f5 | 0;
        let t = Math.imul(seed ^ seed >>> 15, 1 | seed);
        t = t + Math.imul(t ^ t >>> 7, 61 | t) ^ t;
        return ((t ^ t >>> 14) >>> 0) % n;
    }
    const pick = list => list[random(list.length)];

    const narrow = ["a", "b", "c", "A", "k", "s", "1", " ", "\n", "-", "(", "\0", "\xe9", "\xc9", "\xff"];
    const wide = ["あ", "ち", "\u2028", "\u212a", "ſ", "ａ", "\u{1f600}", "\u{1f601}", "\ud83d", "\ude00"];
    const allAtoms = ["a", "b", "c", "k", "S", ".", "[ab]", "[^a]", "[^]", "[]", "\\w", "\\W", "\\s", "\\S", "\\d", "\\n", " ", "\xe9", "[^\\n-]", "あ", "[ぁ-ゖ]", "[^あ]", "[\\ud83d]", "[\\ude00]"];
    const unicodeAtoms = ["\u{1f600}", "[^\u{1f600}]", "[a\u{1f601}]", "\\p{L}", "\\P{Ll}"];

    // A node is { source, match }, and match(position, captures, continuation) returns what the continuation does, or null.
    let subject, steps;
    const tooSlow = { };
    const isLineTerminator = c => c === "\n" || c === "\u2028";
    const splitsPair = i => isUnicode && i > 0 && subject.codePointAt(i - 1) > 0xffff;

    // These are right for the characters above, and ask no RegExp.
    const allCases = [...new Set([...narrow, ...wide].flatMap(c => [c, c.toLowerCase(), c.toUpperCase()]))];
    const canonicalize = c => isUnicode ? c.toUpperCase().toLowerCase() : c > "\x7f" && c.toUpperCase() <= "\x7f" ? c : c.toUpperCase();
    const isSame = (a, b, flags) => a === b || flags.i && !!b && canonicalize(a) === canonicalize(b);
    const predicates = new Map;
    function predicate(source, flags) {
        const key = [source, flags.i, flags.s, isUnicode].join();
        if (!predicates.has(key)) {
            const isWord = c => [..."abcksABCKS1"].some(other => isSame(other, c, flags));
            const isHiragana = c => c === "あ" || c === "ち";
            const isInverted = source.startsWith("[^");
            const content = source[0] === "[" ? source.slice(1 + isInverted, -1) : source;
            const isMember = {
                ".": c => flags.s || !isLineTerminator(c),
                "\\w": isWord,
                "\\W": c => !isWord(c),
                "\\s": c => !c.trim(),
                "\\S": c => c.trim(),
                "\\d": c => c === "1",
                "ぁ-ゖ": isHiragana,
                "\\p{L}": c => isHiragana(c) || c.toLowerCase() !== c.toUpperCase(),
                "\\P{Ll}": c => c === c.toUpperCase(),
            }[content] ?? (c => [...JSON.parse('"' + content + '"')].includes(c));
            const members = new Set([...allCases, "\ude01"].filter(c => [c, ...allCases].some(other => isSame(other, c, flags) && isMember(other)) !== isInverted));
            predicates.set(key, c => members.has(c));
        }
        return predicates.get(key);
    }

    function character(flags, direction) {
        const source = pick(atoms), holds = predicate(source, flags);
        return { source, match(i, captures, k) {
            if (++steps > 4000)
                throw tooSlow;
            const j = i + (splitsPair(i + direction) ? 2 : 1) * direction;
            return j >= 0 && j <= subject.length && holds(subject.substring(i, j)) ? k(j, captures) : null;
        } };
    }

    function backReference(flags, direction) {
        const name = !random(3) && pick([...groupsNamed.keys()]);
        const id = 1 + random(groupCount + (!groupCount || direction < 0 || !random(4)));
        highestReference = Math.max(highestReference, name ? 0 : id);
        const charactersOf = text => isUnicode ? [...text] : text.split("");
        return { source: name ? `\\k<${name}>` : `\\${id}`, match(i, captures, k) {
            const group = name ? groupsNamed.get(name).find(group => captures[group]) : id;
            const text = subject.slice(...captures[group] ?? [0, 0]), j = i + text.length * direction;
            if ((steps += 1 + (text.length >> 2)) > 4000)
                throw tooSlow;
            if (j < 0 || j > subject.length || splitsPair(j))
                return null;
            const actual = charactersOf(subject.substring(i, j));
            return charactersOf(text).every((c, n) => isSame(c, actual[n], flags)) ? k(j, captures) : null;
        } };
    }

    function assertion(flags) {
        const isWord = predicate("\\w", flags);
        const [source, holds] = pick([
            ["^", i => !i || flags.m && isLineTerminator(subject[i - 1])],
            ["$", i => i === subject.length || flags.m && isLineTerminator(subject[i])],
            ["\\b", i => isWord(subject.charAt(i - 1)) !== isWord(subject.charAt(i))],
            ["\\B", i => isWord(subject.charAt(i - 1)) === isWord(subject.charAt(i))],
        ]);
        return { source, match: (i, captures, k) => holds(i) ? k(i, captures) : null };
    }

    function lookaround(flags, depth) {
        const kind = pick(["=", "!", "<=", "<!"]), body = disjunction(flags, kind[0] === "<" ? -1 : 1, depth);
        return { source: `(?${kind}${body.source})`, match(i, captures, k) {
            const inner = body.match(i, captures, (_, result) => result);
            return !inner === kind.endsWith("!") ? k(i, inner ?? captures) : null;
        } };
    }

    function group(flags, direction, depth) {
        if (random(2)) {
            const flag = random(8) ? "" : pick(["i", "m", "s"]);
            const body = disjunction({ ...flags, [flag]: !flags[flag] }, direction, depth);
            return { source: `(?${flag && flags[flag] ? "-" : ""}${flag}:${body.source})`, match: body.match };
        }
        const id = ++groupCount, name = !random(3) && pick(["n", "o"].filter(name => !namesOnPath.has(name)));
        if (name) {
            namesOnPath.add(name);
            groupsNamed.set(name, [...groupsNamed.get(name) ?? [], id]);
        }
        const body = disjunction(flags, direction, depth);
        return { source: `(${name ? `?<${name}>` : ""}${body.source})`, match: (i, captures, k) => body.match(i, captures, (j, inner) => k(j, inner.with(id, [Math.min(i, j), Math.max(i, j)]))) };
    }

    // The table of the non-backtracking engine has 64 positions to a word.
    function largeCount() {
        const size = () => pick([0, 0, 0, 1, 2, 3, 5, random(20), 31 + random(4), 62 + random(5), random(140)]);
        const min = size(), max = random(8) ? min + size() : Infinity;
        return ["{" + min + "," + (max === Infinity ? "" : max) + "}", min, max];
    }

    function term(flags, direction, depth) {
        if (!random(9))
            return assertion(flags);
        if (depth && !random(8))
            return lookaround(flags, depth - 1);
        const firstGroup = groupCount + 1;
        const atom = depth && !random(3) ? group(flags, direction, depth - 1) : hasReferences && !random(groupCount ? 3 : 12) ? backReference(flags, direction) : character(flags, direction);
        const endGroup = groupCount + 1;
        if (random(2))
            return atom;
        const [source, min, max] = hasLargeCounts && random(2) ? largeCount() : pick([["*", 0, Infinity], ["*", 0, Infinity], ["+", 1, Infinity], ["+", 1, Infinity], ["?", 0, 1], ["?", 0, 1], ["{2}", 2, 2], ["{0,2}", 0, 2], ["{1,3}", 1, 3], ["{2,}", 2, Infinity], ["{0}", 0, 0], ["{0,18}", 0, 18]]);
        const isLazy = !random(3);
        function repeat(count, i, captures, k) {
            if (++steps > 4000)
                throw tooSlow;
            if (count === max)
                return k(i, captures);
            const iterate = () => atom.match(i, firstGroup < endGroup ? captures.slice().fill(undefined, firstGroup, endGroup) : captures, (j, inner) => count >= min && j === i ? null : repeat(count + 1, j, inner, k));
            if (count < min)
                return iterate();
            return isLazy ? k(i, captures) ?? iterate() : iterate() ?? k(i, captures);
        }
        return { source: atom.source + source + (isLazy ? "?" : ""), match: (i, captures, k) => repeat(0, i, captures, k) };
    }

    function alternative(flags, direction, depth) {
        const terms = Array.from({ length: pick([0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 5]) }, () => term(flags, direction, depth));
        const ordered = direction > 0 ? terms : terms.toReversed();
        const from = (n, i, captures, k) => n === ordered.length ? k(i, captures) : ordered[n].match(i, captures, (j, inner) => from(n + 1, j, inner, k));
        return { source: terms.map(node => node.source).join(""), match: (i, captures, k) => from(0, i, captures, k) };
    }

    function disjunction(flags, direction, depth) {
        // Only different alternatives can have groups of the same name.
        const names = namesOnPath;
        let allNames = names;
        const alternatives = Array.from({ length: pick([1, 1, 1, 2, 2, 3]) }, () => {
            namesOnPath = new Set(names);
            const result = alternative(flags, direction, depth);
            allNames = allNames.union(namesOnPath);
            return result;
        });
        namesOnPath = allNames;
        return { source: alternatives.map(node => node.source).join("|"), match: (i, captures, k) => alternatives.reduce((result, node) => result ?? node.match(i, captures, k), null) };
    }

    const totals = { compared: 0, matched: 0, tooSlowToCompare: 0 };
    for (let patternSeed = firstSeed; patternSeed < firstSeed + patternCount; ++patternSeed) {
        seed = Math.imul(patternSeed, 0x9e3779b1);
        groupCount = highestReference = 0;
        groupsNamed = new Map;
        namesOnPath = new Set;
        hasReferences = !random(3);
        isUnicode = !random(3);
        atoms = random(3) ? ["a", "b", pick(allAtoms), pick(allAtoms), pick(isUnicode ? unicodeAtoms : allAtoms)] : ["a", "a", "b", "."];
        const flags = { i: !random(4), m: !random(4), s: !random(4), u: isUnicode, y: !random(8), g: true, d: true };
        const pattern = disjunction(flags, 1, hasReferences ? 1 + random(3) : random(4));
        if (highestReference > groupCount)
            continue;
        const regExp = new RegExp(prefix + pattern.source, Object.keys(flags).filter(flag => flags[flag]).join(""));

        const filler = hasLargeCounts ? pick(["a", "a", "ab", "\u{1f600}", "aa\u{1f600}"]) : pick(random(3) ? narrow : wide), hasRuns = random(2);
        for (let n = 0; n < 16; ++n) {
            const characters = ["a", "a", "b", pick(narrow), pick(narrow), ...(random(2) ? [] : [pick(wide), pick(wide)])];
            // The matches in one subject share its table.
            const isNewSubject = !n || random(2);
            if (isNewSubject)
                subject = Array.from({ length: random(12) }, () => hasRuns && !random(3) ? filler.repeat(random(hasLargeCounts ? 150 : 48)) : pick(characters)).join("");
            const start = isNewSubject && random(3) ? 0 : random(subject.length + 1);
            if (splitsPair(start))
                continue;

            let expected = null;
            try {
                steps = 0;
                for (let i = start; i <= (flags.y ? start : subject.length) && !expected; ++i) {
                    if (!splitsPair(i))
                        expected = pattern.match(i, Array(groupCount + 1).fill(), (j, captures) => captures.with(0, [i, j]));
                }
            } catch (error) {
                if (error !== tooSlow && !(error instanceof RangeError))
                    throw error;
                ++totals.tooSlowToCompare;
                continue;
            }

            regExp.lastIndex = start;
            const indices = regExp.exec(subject)?.indices;
            regExp.lastIndex = start;
            const actual = JSON.stringify([indices, regExp.test(subject) ? [RegExp.leftContext.length, regExp.lastIndex] : regExp.lastIndex]);
            if (actual !== JSON.stringify([expected, expected?.[0] ?? 0])) {
                report(`seed ${patternSeed}: ${regExp} on ${JSON.stringify(subject)} from ${start}: expected ${JSON.stringify(expected)}, exec and test gave ${actual}`);
                break;
            }
            ++totals.compared;
            totals.matched += !!expected;
        }
    }
    return totals;
}
