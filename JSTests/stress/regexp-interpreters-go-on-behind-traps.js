//@ requireOptions("--useRegExpJIT=0", "--useRegExpSampleTimer=0", "--regExpSampleInterval=0.05", "--useRegExpRacerThread=0")
//@ runDefault("--useRegExpFlatProgram=0")
//@ run("flat-program", "--useRegExpImageMode=1")
//@ run("checking-mode", "--validateRegExpFlatProgram=1")

// Without a thread of its own the non-backtracking engine runs at traps, so these matches meet many, and end before it does.

function check({ source, flags }, turn, captures) {
    const regExp = new RegExp(`^(?:${source};)+$`, flags);
    const subject = (turn + ";").repeat(20000);
    const lostRaces = () => {
        const { raced, answeredByLinearEngine } = $vm.regExpLinearEngineCounts();
        return raced - answeredByLinearEngine;
    };
    for (let attempts = 0, before = lostRaces(); lostRaces() < before + 3; ++attempts) {
        const actual = JSON.stringify(regExp.exec(subject)?.slice(1));
        if (actual !== JSON.stringify(captures))
            throw new Error(`${regExp}: expected ${JSON.stringify(captures)} but got ${actual}`);
        if (attempts > 10000)
            throw new Error(`${regExp} has not gone on behind a trap`);
    }
}

check(/(a*)a(\w+?)c{2}\d{3}/, "aaabbcc123", ["aa", "bb"]);
check(/(?:(x)|(a)b|(a)c|(y))(?:z|)\b/, "ac", [undefined, undefined, "a", undefined]);
check(/(?:(a)|(b)){3}(?:(c)d?)*?(e?)*f/, "abacdceef", ["a", undefined, "c", "e"]);
check(/((?:(a+)b)+)ab/, "abaabab", ["abaab", "aa"]);
check(/(?=(a+))(?!ab)\w+(?<=(a+)b)(?<!c)/, "aab", ["aa", "aa"]);
check(/(\w+)(?<=a[^;]*b[^;]*?c\d*)/, "axbxbxcxc12", ["axbxbxcxc12"]);
check(/<((?:(?!ab).)*)ab((?:(?!cd).)+?)>/, "<xaxaabxcxc>", ["xaxa", "xcxc"]);
check(/(\w+)-\1\B./i, "ab-ABc", ["ab"]);
check(/(.)\u{1f600}+([^;]*?)\u3042/u, "\u{1f601}\u{1f600}\u{1f600}x\u3042", ["\u{1f601}", "x"]);
check(/(?:(?<n>a)|(?<n>b))\k<n>/, "bb", [undefined, "b"]);
