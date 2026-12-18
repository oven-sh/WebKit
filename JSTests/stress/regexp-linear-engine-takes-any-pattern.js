//@ requireOptions("--forceRegExpLinearEngine=1")
//@ runDefault
//@ run("table", "--useRegExpLinearAutomata=0")
//@ run("counters", "--regExpLinearUnrollingLimit=0")
//@ run("no-memory", "--regExpLinearMemoryLimit=0")
//@ run("counters-no-memory", "--regExpLinearUnrollingLimit=0", "--regExpLinearMemoryLimit=0")

// The engine declines none of these, and its work is a polynomial of their size.

const remembersTexts = !!jscOptions().regExpLinearMemoryLimit;

function stepsOf(source, subject, expected) {
    const regExp = new RegExp(source);
    const before = $vm.regExpLinearEngineCounts();
    const actual = regExp.exec(subject);
    const after = $vm.regExpLinearEngineCounts();
    const name = String(source).slice(0, 80);
    if (after.answeredByLinearEngine === before.answeredByLinearEngine)
        throw new Error(`${name} was declined`);
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${name}: expected ${JSON.stringify(expected).slice(0, 80)} but got ${JSON.stringify(actual).slice(0, 80)}`);
    return after.stepsOfLinearEngine - before.stepsOfLinearEngine;
}

// The function makes a pattern, a subject and the match, for a size and then for twice that.
function checkDegree(degree, size, make) {
    const [small, large] = [size, 2 * size].map(n => stepsOf(...make(n)));
    if (large > 1.5 * 2 ** degree * small)
        throw new Error(`${make}: ${small} steps for ${size}, and ${large} for twice that`);
}

const a = n => "a".repeat(n);
const nest = (depth, open, inner, close) => open.repeat(depth) + inner + close.repeat(depth);

// Counts of one character, with and without surrogate pairs.
checkDegree(1, 400000, n => [`a[ab]{${n}}!`, a(n + 9) + "!", [a(n + 1) + "!"]]);
checkDegree(1, 400000, n => [`[ab]{1,${n}}!`, a(n + 9) + "!", [a(n) + "!"]]);
checkDegree(1, 400000, n => [new RegExp(`(?<=^(.{${n}})(.{1,${n}}?))!`, "u"), "a\u{1f600}".repeat(n) + "!", ["!", ...Array(2).fill("a\u{1f600}".repeat(n / 2))]]);

// Counts of groups. Only the last of these subjects has few enough words.
checkDegree(1, 2000, n => [/^(?:\w{1,500}\s?){1,500}$|!/, a(n) + "!", ["!"]]);
checkDegree(2, 400, n => [`^(?:\\w{1,${n}}\\s?){1,${n}}$`, "aaa ".repeat(n + 1), null]);
checkDegree(2, 400, n => [`^(?:(?:a|aa){1,${n}}\\s?){1,${n}}$`, "aaa ".repeat(n + 1), null]);
checkDegree(3, 50, n => [`^(?:(a|aa){1,${n}}?\\s?){1,${n}}$`, "aaa ".repeat(n), ["aaa ".repeat(n), "a"]]);

// Each position is reached with many counts, and the table cannot see that the end fails.
checkDegree(1, 100, n => [`^(?:a|aa){1,${n}}(.)\\1$`, a(2 * n) + "b", null]);
checkDegree(3, 50, n => [`^(?:(?:a|aa){1,${n}}){${n}}(.)\\1$`, a(2 * n) + "b", null]);

// The first end of each inner count is the right one.
checkDegree(1, 1000, n => [/^(?:(?:(?:(a|aa){1,300}\s?){1,300},?){1,300};?){1,300}$/, a(n), [a(n), "a"]]);

// More mandatory iterations than characters.
checkDegree(2, 100, n => [/^(a?){1000000000}$/, a(n), [a(n), ""]]);
checkDegree(2, 100, n => [/^(|a){1000000000}$/, a(n), [a(n), "a"]]);
checkDegree(3, 32, n => [/^(?:(?:(a|\b){1000}){1000}){1000}$/, a(n), [a(n), ""]]);

// Each level doubles the copies that it would take to unroll these.
checkDegree(1, 40, depth => [`^(?:${nest(depth, "(?:", "a", "){1,2}")}\\s?){1,3}$`, "aaaaaa ".repeat(4), null]);
checkDegree(1, 40, depth => [`^${nest(depth, "(?:", "(a?)", "){2}")}$`, a(10), [a(10), ""]]);
checkDegree(1, 40, depth => [`^${nest(depth, "(?:", "(a*)", ")+")}$`, a(10), [a(10), a(10)]]);

// Too many lookarounds, too deep ones and too many symbols for the automata.
checkDegree(1, 300, n => ["(?=aa)".repeat(n) + "a?".repeat(40) + "$|!", a(40) + "!", ["!"]]);
checkDegree(1, 20, depth => [nest(depth, "(?=a*", "(b)", ")"), a(40) + "!" + a(40) + "b", ["", "b"]]);
checkDegree(1, 17000, n => ["^(?:a+)+$|" + Array.from({ length: n }, (_, i) => String.fromCharCode(0x4e00 + i)).join("") + "|!", a(40) + "!", ["!"]]);

// Lookarounds with backreferences, in each other and around a choice.
checkDegree(1, 20, depth => ["^(.)" + nest(depth, "(?=.*", "\\1$", ")"), a(40) + "b", null]);
checkDegree(1, 20, depth => ["^(.)" + nest(depth, "(?=(?:.", "(\\1)", ")+)"), a(2 * 40 + 2), ["a", "a", "a"]]);
checkDegree(1, 1000, n => [/^(.)(?!(?:.+)+\1$)/, a(n) + "b", ["a", "a"]]);

// Each part of the subject is a text of the group. They do not all fit in any memory.
checkDegree(2, 200, n => [/^(\w+\s?)+\1$/, a(n) + "b", null]);
checkDegree(2, 200, n => [/^(\w+?\s?)*?\1$/, a(n) + "b", null]);
checkDegree(2, 200, n => [/(?<=^\1(\s?\w+)+)!/, `b${a(n)}!`, null]);
checkDegree(2, 100, n => [/^(\w+\s?){1,30}\1$/, a(n) + "b", null]);
checkDegree(2, 100, n => [/^(?:(?=(\w+))\w+\s?)+\1$/, a(n) + "b", null]);
checkDegree(remembersTexts ? 3 : 4, 20, n => [/^(\w+)+(\w+)+\1\2$/, a(n) + "b", null]);
checkDegree(3, 20, n => [/^((\w+)+)+\1\2$/, a(n) + "b", null]);
