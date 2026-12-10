// Each thread has subjects of its own, so a result that another thread has written over is noticed.
function matchInParallel(rounds, iterations) {
    for (let round = 0; round < rounds; ++round) {
        // No thread has compiled these yet.
        const unused = `|@${round}@`;
        const groups = new RegExp(`(a+)(b+)(c)?${unused}`);
        const named = new RegExp(`(?<as>a+)(?<bs>b+)|(?<as>z)${unused}`, "d");
        const global = new RegExp(`(b)(b*)${unused}`, "g");
        const backReference = new RegExp(`(?<=-)(a+)b+=\\1${unused}`, "u");
        const long = new RegExp(`(a+)${"(?:x|y)?".repeat(10)}(b+)${unused}`);
        const atom = new RegExp(`#${round}#`, "g");
        const characterClass = new RegExp(`[=${String.fromCharCode(0x100 + round)}]`, "g");

        inParallel(4, index => {
            const as = "a".repeat(index + 1);
            const bs = "b".repeat(2 * index + 1);
            for (let i = 0; i < iterations; ++i) {
                const prefix = (i & 1 ? "あ" : "-") + "-".repeat(1 + 3 * index);
                const suffix = `=${as}#${round}#`;
                const subject = prefix + as + bs + suffix;

                const match = groups.exec(subject);
                shouldBe(match.index, prefix.length);
                shouldBe(match.join(), `${as}${bs},${as},${bs},`);
                shouldBe(RegExp.$2, bs);
                shouldBe(RegExp.leftContext, prefix);

                const namedMatch = named.exec(subject);
                shouldBe(namedMatch.groups.as, as);
                shouldBe(namedMatch.indices.groups.bs[0], prefix.length + as.length);
                shouldBe(subject.replace(named, "$<bs>$<as>"), prefix + bs + as + suffix);

                shouldBe(subject.replace(global, "[$2]"), `${prefix}${as}[${bs.slice(1)}]${suffix}`);
                shouldBe(subject.replace(global, (_, first, rest) => rest.length), prefix + as + 2 * index + suffix);
                shouldBe(subject.match(global).join(), bs);
                shouldBe([...subject.matchAll(global)][0][2], bs.slice(1));
                shouldBe(subject.split(global).join(), `${prefix}${as},b,${bs.slice(1)},${suffix}`);
                shouldBe(subject.search(global), prefix.length + as.length);

                shouldBe(backReference.test(subject), true);
                shouldBe(RegExp.$1, as);
                shouldBe(long.exec(subject)[2], bs);
                shouldBe(subject.match(atom).length, 1);
                shouldBe(subject.split(characterClass)[0], prefix + as + bs);
                shouldBe(/(b+)=/.exec(subject)[1], bs);
                shouldBe(new RegExp(groups).exec(subject)[1], as);
            }
        });
        shouldBe(groups.exec("aab")[1], "aa");
    }
}
