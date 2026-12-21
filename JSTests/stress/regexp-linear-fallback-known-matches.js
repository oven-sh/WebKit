//@ requireOptions("--useRegExpSampleTimer=0", "--regExpSampleInterval=0.05", "--regExpLinearEngineTimeShare=1")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Whatever a program does in the middle of a search whose next matches are known, it gets what backtracking would have given it.
// For a long run: jsc <options> regexp-linear-fallback-known-matches.js -- <seed> <rounds>

let seed;
function random(n) {
    seed = seed + 0x6d2b79f5 | 0;
    const mixed = Math.imul(seed ^ seed >>> 15, 1 | seed);
    return ((mixed ^ mixed + Math.imul(mixed ^ mixed >>> 7, 61 | mixed)) >>> 8) % n;
}
const pick = choices => choices[random(choices.length)];

const sources = [
    /a/, /(a)|(b)/, /a*/, /(?:)/, /\b/, /\B(.)?/, /(a+)(b)?/, /(?<=(a))b*/, /(?=(..))/, /^.|$/, /(.)\1/, /(?<n>a)b|(?<n>b)a/, /[^ab]/, /(?:(a)|b){2,3}?/, /-.*/,
    /(?<!a)(?![ab])/, /a|ab|(b-)/, /\ude00|(\ud83d)/,
].map(regExp => regExp.source);

function makeSubjects() {
    const pieces = ["a", "a", "b", "A", "-", "\n", "ab", ...pick([[], ["\u{1f600}", "\u{1f600}", "\ud83d", "\ude00"]])];
    const length = 300 + random(900);
    const text = () => Array.from({ length }, () => pick(pieces)).join("").slice(0, length);
    const first = text();
    // They share their length, their text, or their characters.
    return [first, first, text(), [...first].join(""), first.slice(1), first.slice(0, -1), "b" + first.slice(1), text];
}

function run(firstSeed, prefix) {
    seed = firstSeed;
    const log = [];
    const source = prefix + pick(sources), flags = pick(["", "", "u", "m", "s"]);
    const regExps = ["g", "g", "g", "gd", "gi", "y", "gy"].map(more => new RegExp(source, flags + more));
    const subjects = makeSubjects();
    const pickSubject = () => (subject => typeof subject === "string" ? subject : subject())(pick(subjects));

    function note(match) {
        log.push(match?.index === undefined ? match : [match.index, ...match, match.groups, match.indices]);
        if (match && !random(30))
            log.push(RegExp.lastMatch, RegExp.$1, RegExp.$2, RegExp.leftContext.length);
        return match;
    }

    let depth = 0;
    function disturb(regExp, subject) {
        switch (random(400)) {
        case 0:
            return edenGC();
        case 1:
            return log.push(subject in { });
        case 2:
            return depth < 2 && search(pick([regExp, pick(regExps)]), pick([subject, pickSubject()]));
        case 3:
        case 4:
            return log.push(pickSubject().search(regExp));
        case 5:
        case 6:
            return regExp.lastIndex = Math.max(0, regExp.lastIndex + random(12) - 4);
        }
    }

    function loop(regExp, subject, step) {
        regExp.lastIndex = 0;
        for (let i = random(2000); i-- && regExp.lastIndex <= subject.length;) {
            const start = regExp.lastIndex;
            note(step());
            log.push(regExp.lastIndex);
            regExp.lastIndex = Math.max(regExp.lastIndex, start + 1);
            disturb(regExp, subject);
        }
    }

    function search(regExp, subject) {
        ++depth;
        pick([
            () => log.push(subject.match(regExp)),
            () => log.push(subject.split(regExp)),
            () => log.push(subject.replace(regExp, pick(["", "x", "[$1$2$<n>$&]"]))),
            () => log.push(subject.replace(regExp, (...values) => (disturb(regExp, subject), values.filter(value => value !== subject).map(value => typeof value === "object" ? value.n : value).join()))),
            () => regExp.global && subject.matchAll(regExp).forEach(match => (note(match), disturb(regExp, subject))),
            () => loop(regExp, subject, () => regExp.exec(subject)),
            () => loop(regExp, subject, () => regExp.test(subject)),
            () => loop(regExp, subject, () => random(50) ? regExp.test(subject) : regExp.exec(subject)),
        ])();
        --depth;
    }

    for (let i = 0; i < 3; ++i)
        search(pick(regExps), pickSubject());
    return JSON.stringify(log);
}

const [firstSeed = 1, rounds = 40] = globalThis.arguments?.map(Number) ?? [];
const knownMatches = () => (({ answeredByLinearEngine, raced }) => answeredByLinearEngine - raced)($vm.regExpLinearEngineCounts());
for (let i = 0; i < rounds || knownMatches() < 1000; ++i) {
    if (i === 20 * rounds)
        throw new Error(`only ${knownMatches()} matches were known`);
    // This alternative takes some time and fails.
    if (run(firstSeed + i, "[^]?[^]?[^]?[^]?[^]?[^]?[^]?[^]?[^]?\\b\\B|") !== run(firstSeed + i, ""))
        throw new Error(`seed ${firstSeed + i}`);
}
