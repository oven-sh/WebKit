// The name that a property gets from a 16-bit key is 8-bit if its text is Latin-1. The name is the atom of that text for
// the whole process, so a 16-bit one would also be the name of everybody who asks for the text later.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error("bad value: " + actual + ", expected " + expected);
}

function flatten(string) {
    Symbol(string);
    return string;
}

const waysToMakeKey = [
    text => $vm.make16BitStringIfPossible(text),
    text => $vm.make16BitStringIfPossible(text.slice(0, 5)) + text.slice(5),
    text => ("\u3042" + text).slice(1),
    text => flatten(("\u3042" + text).slice(1)),
];

const waysToMakeProperty = [
    key => ({ [key]: 1 }),
    key => {
        const object = { };
        object[key] = 1;
        return object;
    },
    key => Object.defineProperty({ }, key, { value: 1, enumerable: true }),
    key => Object.fromEntries([[key, 1]]),
];

let numberOfTexts = 0;

// A rope of 3000 characters is resolved on the heap, and not on the stack.
for (const padding of ["", "-".repeat(40), "-".repeat(3000)]) {
    for (const [lastCharacter, isLatin1] of [["z", true], ["\u00FF", true], ["\u0100", false]]) {
        for (const makeKey of waysToMakeKey) {
            for (const makeProperty of waysToMakeProperty) {
                const text = "nameThatNobodyHas" + numberOfTexts++ + padding + lastCharacter;
                const object = makeProperty(makeKey(text));
                const [name] = Object.keys(object);
                shouldBe(name, text);
                shouldBe(is8BitString(name), isLatin1);
                shouldBe(object[text], 1);
            }
        }
    }
}

// The key has the characters of the name from then on. A rope and a substring that were made of it before still say 16-bit.
function useAfterNarrowing(text) {
    const key = $vm.make16BitStringIfPossible(text);
    const substring = key.slice(4, 15);
    const rope = key + "\u3042";
    const object = { [key]: 1 };
    shouldBe(is8BitString(key), typeof Thread === "undefined"); // With threads, a flat string keeps its width.
    shouldBe(substring.charCodeAt(10), "N".charCodeAt(0));
    shouldBe(substring, "ThatIsUsedN");
    shouldBe(rope, text + "\u3042");
    return object;
}
noInline(useAfterNarrowing);

for (let i = 0; i < testLoopCount; ++i)
    useAfterNarrowing("nameThatIsUsedNarrowed" + i);
