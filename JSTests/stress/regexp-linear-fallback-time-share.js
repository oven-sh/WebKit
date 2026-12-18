//@ skip if $buildType == "debug" or $asan or $hostOS == "windows"
//@ requireOptions("--useRegExpSpareProcessor=0", "--useDFGJIT=0")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")

// What the fallback costs where it does not help. The DFG would fold some of the matches.

load("./resources/regexp-linear-counts.js", "caller relative");

function repeatFor(seconds, action) {
    const begin = $vm.currentCPUTime();
    const counts = countsOf(() => {
        while ($vm.currentCPUTime() - begin < seconds)
            action();
    });
    return { ...counts, seconds: $vm.currentCPUTime() - begin };
}

// It can be ahead by what it cannot stop in.
function shouldStayWithinShare(what, action) {
    const { secondsOfRacer, seconds } = repeatFor(1, action);
    shouldBeWithin(secondsOfRacer, 0, 0.005 + 2 * seconds * jscOptions().regExpLinearEngineTimeShare, what);
}

const a = n => "a".repeat(n);
const tags = Array.from({ length: 3000 }, (_, i) => `<t${i}>`).join("") + "</t>";
const words = Array.from({ length: 3000 }, (_, i) => "w" + i % 1500).join(" ");
const text = "lorem ipsum, ".repeat(300000) + "x=1;";
const manyGroups = new RegExp(`^(?:.*.*[#%]|(?:${Array(400).fill("(a)").join("|")})a)`);

shouldStayWithinShare("short matches", () => /^(a+)+$/.test(a(100)));
shouldStayWithinShare("a long subject", () => /,? *x=\d/.test(text));
shouldStayWithinShare("a long search", () => text.replace(/\w+/g, ""));
shouldStayWithinShare("many texts", () => /<(\w+)>.*?<\/\1>/.test(tags));
shouldStayWithinShare("many texts in many matches", () => words.match(/\b(\w+)\b(?=.*\b\1\b)/g));
shouldStayWithinShare("pauses between matches", () => /<(\w+)>.*?<\/\1>/.test(tags) || sleepSeconds(0.05));
shouldStayWithinShare("large state", () => manyGroups.exec(a(2000)));
shouldStayWithinShare("windows", () => a(20000).match(/a(?=(.{1,300}))/g));
shouldStayWithinShare("counted captures", () => a(3000).replace(/a(?=(.){1,200})/g, "$1"));
let serial = 0;
for (const costly of ["xy".repeat(20000), "(?:(?:!|xy){1,200}){1,200}", "(?:!{1,1000}){1,1000}", "!\\p{L}\\p{N}\\p{M}", "![\\p{L}--\\p{Lu}]", "!\\p{RGI_Emoji}"])
    shouldStayWithinShare(costly.slice(0, 30), () => new RegExp(`(?:a|c)a*b\\b|${costly}${++serial}`, "v").test(a(3000) + "bb"));

// The share is enough to end attacks. While they go on, each is noticed sooner than the first.
for (let seconds = 0, wins = 0; wins < 100; ++seconds) {
    shouldBeWithin(seconds, 0, 10, "seconds with few wins");
    const attacks = repeatFor(1, () => /^(a+)+$/.test(a(1000) + "!"));
    shouldBeWithin(attacks.givenUp, 0, 0, "attacks that were given up");
    wins = attacks.answeredByLinearEngine - attacks.answeredInHeadStart;
    shouldBeWithin(wins, 30, Infinity, "races won in a second");
}

// That is over soon.
repeatFor(0.2, () => /^(a+)+$/.test(a(100)));
shouldStayWithinShare("behind attacks", () => /<(\w+)>.*?<\/\1>/.test(tags));
