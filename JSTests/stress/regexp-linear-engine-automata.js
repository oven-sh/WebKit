//@ runDefault("--forceRegExpLinearEngine=1", "--regExpLinearCacheSize=100000")

// The table answers where an automaton falls behind, so no result shows that one has too many states. Its steps and its size do.

let seed = 1;
function textOf(...pieces) {
    return Array.from({ length: 4000 }, () => {
        seed = Math.imul(seed, 1103515245) + 12345;
        return pieces[(seed >>> 16) % pieces.length];
    }).join("");
}

// The steps are counted in the last subject. The others are to build states.
function checkStepsPerCharacter(regExp, subjects, min, max) {
    let before;
    for (const subject of subjects) {
        before = $vm.regExpLinearEngineCounts().stepsOfLinearEngine;
        regExp.exec(subject);
    }
    const steps = ($vm.regExpLinearEngineCounts().stepsOfLinearEngine - before) / subjects.at(-1).length;
    if (steps < min || steps > max)
        throw new Error(`${regExp} takes ${steps} steps for a character`);
}

function sizeOfMatchers() {
    return $vm.regExpLinearEngineCounts().bytesOfMatchers;
}

const letters = Array.from({ length: 8 }, () => textOf("a", "b"));
const fields = Array.from({ length: 8 }, () => textOf("a,", ","));

// Nearly every character leads to a new state. They are paid for, and the cache is cleared again and again.
const manyStates = /a[ab]{20}c/;
checkStepsPerCharacter(manyStates, letters, 2, 40);
const size = sizeOfMatchers();
if (size < 50000 || size > 250000)
    throw new Error(`${manyStates} keeps ${size} bytes`);

// Of the threads in a counted repetition, one with more iterations left stands for those that come after it. In a lookaround, for all.
checkStepsPerCharacter(/^[ab]*a[ab]{0,20}c/, letters, 1, 2);
checkStepsPerCharacter(/^(?=[ab]*?a[ab]{0,20}c)/, letters, 1, 2);
// Where a thread is tells where it began. With surrogate pairs it does not, and each start that is moved costs a step.
checkStepsPerCharacter(/.{1,30}c/, letters, 1, 3);
checkStepsPerCharacter(/.{1,30}c/u, letters, 2, 100);
// A large count is unrolled for them once the tables have taken as long as that does, or before one that would.
const largeCount = /^(?:[ab]{1,3000}c)?[ab]*$/;
checkStepsPerCharacter(largeCount, letters.slice(0, 1), 2, 10);
checkStepsPerCharacter(largeCount, Array.from({ length: 100 }, (_, i) => "ac" + letters[i % 8]), 1, 1.1);
checkStepsPerCharacter(/^(?:[ab]{1,3000}d)?[ab]*$/, ["ad" + letters[0].repeat(100)], 1, 1.1);

// A lookaround is not asked where what follows it fails.
checkStepsPerCharacter(/(?=.*d)c/, letters, 1, 2);
// States do not differ by which of the earlier groups were skipped, also behind a thread that has no use for any.
checkStepsPerCharacter(new RegExp(`^(?:.*c|(?:${"(a)?,".repeat(20)})*$)`), fields, 1, 8);

// More symbols than fit in a byte, and more tags than LinearInstruction::bitOfTag() tells apart.
const characters = Array.from({ length: 16000 }, (_, i) => String.fromCharCode(0x4e00 + i));
const behind = new RegExp(characters.slice(0, 300).map(character => `(?<=${character})(!)`).join("|"));
for (const i of [0, 30, 31, 32, 255, 256, 299]) {
    const groups = behind.exec(`!${characters[i]}!`)?.slice(1);
    if (groups?.[i] !== "!" || groups.join("") !== "!")
        throw new Error(`wrong groups behind character ${i}`);
}

// Behind each of the characters a match begins in another state, and a turn is too short to pay for one.
const manyStarts = new RegExp(Array.from({ length: 14 }, (_, bit) => `(?<=[${characters.filter((_, i) => i >> bit & 1).join("")}])!`).join("|"), "y");
for (let i = 1; i < 400; ++i) {
    manyStarts.lastIndex = 1;
    if (!manyStarts.test(characters[i] + "!"))
        throw new Error(`no match behind character ${i}`);
}
if (sizeOfMatchers() > 3000000)
    throw new Error("start states have outgrown the cache");
