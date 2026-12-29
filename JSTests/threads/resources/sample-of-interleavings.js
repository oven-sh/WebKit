load("./interleavings.js", "caller relative");

// All of the sample would take too long for one test. Each part has a jit-interleavings-<part>.js, and jit-interleavings.js has the rest.
// A space is in the first part that matches its name.
const partsOfSample = { "pinned-other-kinds": /^pinned of other kinds/, "restricted": /restricted/, "pinned": /^pinned/, "facts": /facts/, "random": /^random/, "private": /^private/ };
const partOfSpace = name => Object.keys(partsOfSample).find(part => partsOfSample[part].test(name)) ?? "rest";

function sampleInterleavings(part)
{
    if (!Object.keys(spacesOfInterleavings).some(name => partOfSpace(name) === part))
        throw new Error(`the part "${part}" has no space`);

    const failures = [];
    for (const [name, size] of Object.entries(spacesOfInterleavings)) {
        if (partOfSpace(name) !== part)
            continue;
        // The stride is a prime beyond the number of setups, so it gives another function and another setup each time.
        const count = /pinned(?! racing| first)|flag/.test(name) ? size : /unfired|racing|first/.test(name) ? 4 : 30;
        // Only the first pinned programs race here. Some later ones need reads to keep their order, which they do not on ARM64.
        const range = name === "pinned first fires" ? { first: 7, stride: 8 } : { count, stride: count === size ? 1 : name === "pinned racing" ? 7 : 199 };
        try {
            // On a busy machine two free threads need not overlap.
            if (!searchInterleavings(name, range).right && !name.includes("racing") && (!name.includes("first") || $vm.meetBetweenInstructions))
                failures.push(`no program of "${name}" ran to its end in the ${tierNames[requiredTier]}`);
        } catch (error) {
            failures.push(error.message);
        }
    }
    if (failures.length)
        throw new Error(failures.join("\n"));
}
