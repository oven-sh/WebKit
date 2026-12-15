//@ requireOptions("--regExpLinearEngineTimeShare=0.5") if $buildType == "debug"
//@ runDefault("--regExpLinearCacheSize=100000")
//@ run("image", "--useRegExpImageMode=1", "--regExpLinearCacheSize=100000")

// An automaton with these captures has a state for each combination of empty fields. It takes minutes to get through the subject.

load("./resources/regexp-time-limit.js", "caller relative");

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

let seed = 1;
const fields = Array.from({ length: 20000 }, () => (seed = Math.imul(seed, 1103515245) + 12345 >>> 0) >>> 31 ? "a" : "");
const line = fields.join(",");
const decoy = ",".repeat(20);
const count = 100;

const forward = "(.*),".repeat(count) + "P";
const lastFields = [fields.slice(0, 1 - count).join(","), ...fields.slice(1 - count)];
shouldBe(new RegExp(`^${forward}`).exec(`${line},aP`), null, "no match");
shouldBe(new RegExp(forward).exec(`a,\n${line},P${decoy}`), [`${line},P`, ...lastFields], "match");
shouldBe(new RegExp(`^(?=${forward})`).exec(`${line},P${decoy}`), ["", ...lastFields], "lookahead");

const firstFields = [...fields.slice(0, count - 1), fields.slice(count - 1).join(",")];
shouldBe(new RegExp(`$(?<=P${",(.*)".repeat(count)})`).exec(`${decoy}P,${line}`), ["", ...firstFields], "lookbehind");

// These states are large but few, and the table would have to be filled for the whole subject.
const word = "a".repeat(80);
const stepsBefore = $vm.regExpLinearEngineCounts().stepsOfLinearEngine;
shouldBe(new RegExp(`^${"(a?)".repeat(80)}a{80}(?!c{20000})`).exec(word.padEnd(6000000, "b")), [word, ...Array(80).fill("")], "short match in a long subject");
shouldBe($vm.regExpLinearEngineCounts().stepsOfLinearEngine - stepsBefore < 100000000, true, "steps");
shouldNotHaveTakenMinutes();
