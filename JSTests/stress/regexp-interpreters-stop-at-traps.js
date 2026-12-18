//@ requireOptions("--useRegExpJIT=0", "--useRegExpLastTurn=0", "--regExpLinearEngineTimeShare=1", "--maxRegExpStackSize=65536", "--regExpHeadStart=0")
//@ runDefault("--useRegExpFlatProgram=0")
//@ run("flat-program", "--useRegExpImageMode=1")
//@ run("checking-mode", "--validateRegExpFlatProgram=1")

// Wherever an interpreter loops, it has to come to a trap. Without a last turn there is no other way to the non-backtracking engine.

load("./resources/regexp-time-limit.js", "caller relative");

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

function check(what, { source, flags }, subject) {
    const regExp = new RegExp(source.endsWith("!") ? source : source + "|!", flags);
    const endOf = match => match && match.index + match[0].length;
    for (const end of ["\n!", "\n!\u3042"]) {
        const before = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
        shouldBe(endOf(regExp.exec(subject + end)), subject.length + 2, what);
        shouldBe($vm.regExpLinearEngineCounts().answeredByLinearEngine - before, 1, what + ", answers");
        shouldBe(endOf(regExp.exec(subject.slice(-3) + end)), 5, what + ", with the traps that are left");
        shouldNotHaveTakenMinutes();
    }
}

const a = count => "a".repeat(count);

check("attempts", /a+$|[ab]+x/, a(400000));
check("runs", /^a*a*a*a*a*[bc]/, a(3000000));
check("full machine", /a+$|[ab]+x|(?<=b+)c/, a(400000));
check("backreference", /(["'])[^]*?\1[xy]/, "'".repeat(100000));
check("ends of a run", /(['-])[^-]*?=\1\n!/, "'=x".repeat(200000) + "-=-");
check("greedy run of a lookbehind", /(?<=(?=a*b)a.*)$/m, a(400000));
check("lazy run of a lookbehind", /(?<=(?=a*b)a.*?)$/m, a(400000));
check("steps backward by character", /(?<=b.*)-|a+$|[ab]+x/, "-".repeat(10000) + a(400000));
check("counted turns", /^(?:\w{1,500} ?){1,5000}$/, a(60));
check("surrogates", /\u{1f600}+$|[^\n]+x/u, "\u{1f600}".repeat(200000));
check("duplicate names", /^(?:(?<n>a)|(?<n>a))+$/, a(60));
check("large pattern", new RegExp("a+$|[ab]+x|^" + "\\d\\s".repeat(5000)), a(400000));

// The bytecode that is not behind a flat program gives these up. Without the ahead-of-time compiler, the option changes nothing.
if (jscOptions().useRegExpImageMode && $vm.aotBuiltinMismatches) {
    check("too many frames", /^(?:[-\n!]|(?=a*\n)a|)*/, "-".repeat(10000) + a(400000));
    check("dropped frames", /^(?:a*b|[-a\n!]|)*/, "-".repeat(10000) + a(400000));
    check("too many frames for any flat program", /^(?:(a)(b)){2000}a*?[ab]+x/, "ab".repeat(2000) + a(400000));
}

// Whether an op of a flat program can trap must not depend on its operands.
for (let count = 2 ** 27; count < 2 ** 32; count += 2 ** 28)
    check("at most " + count, new RegExp("^" + `[ab]{0,${count}}`.repeat(6) + "[bc]"), a(40000));
