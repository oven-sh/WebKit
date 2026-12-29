//@ skip unless $hostOS == "linux" and $architecture == "x86_64"
//@ slow!
//@ $skipModes.merge([:default, :no_jit_destroy_vm, :small_heap, :collect_continuously]) # They have no JIT code to step through.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--validateDFGClobberize=1")
globalThis.hotRaceOptions = { places: 500, ...globalThis.hotRaceOptions };
load("./resources/hot-races.js", "caller relative");

// Races whose window is between two instructions of one access, which a loop hardly ever hits.
const script = `const parts = ["the first part, ", "and the rest"], whole = parts.join(""), table = { [whole]: 1 }, map = new Map([[whole, 1]]);
    const atoms = Object.keys({ other: 0, [whole]: 0 }), empty = { }`;
const strings = {
    rope: "parts[0] + parts[1]",
    flat: "parts.join('')",
    substring: "['<', whole].join('').slice(1)",
    "wide rope": "['\\u1234', parts[0]].join('').slice(1) + parts[1]",
};
const groups = { };
for (const [name, string] of Object.entries(strings)) {
    groups[name] = {
        script,
        isRepeatable: true,
        subjects: [string],
        reads: lines`
            x.length
            x.charCodeAt(20)
            x.slice(4, 20)
            is8BitString(x + parts[1])
            is8BitString(parts[1] + x)
            x === whole
            table[x]
            table.hasOwnProperty(x)
            map.get(x)
            atoms.indexOf(x)
            [parts[0], whole].indexOf(x)
            /rest$/.test(x)`,
        changes: ["empty[x]"],
    };
    // The code has only seen atoms, and this string becomes one after its contents have been loaded.
    groups[`${name} among atoms`] = {
        script,
        isRepeatable: true,
        rehearse: "empty[x]",
        subjects: [string],
        reads: lines`
            x === "the first part, and the rest"
            table[x]
            x in table
            table.hasOwnProperty(x)
            (() => { switch (x) { case "the first part, and the rest": return 1; case "other": case "another": return 2; } })()`,
        changes: ["empty[x]"],
    };
}

groups["read-only lastIndex"] = {
    subjects: ["{ regExp: /a/, fixedAt: -1 }"],
    reads: ["x.fixedAt < 0 ? (regExp => (regExp.lastIndex = 1, regExp.lastIndex = regExp.lastIndex + 1, true))(x.regExp) : x.regExp.lastIndex === x.fixedAt"],
    changes: ["x.fixedAt = Object.defineProperty(x.regExp, 'lastIndex', { writable: false }).lastIndex"],
};
// validateDFGClobberize stops a node that runs JavaScript without saying that it may.
groups["object in lastIndex"] = {
    script: "const sticky = /b/y",
    isRepeatable: true,
    subjects: ["(sticky.lastIndex = 0, { regExp: /b/y, string: ['a', 'b'].join('') })"],
    reads: lines`
        sticky.exec(x.string)
        x.string.match(x.regExp)
        x.string.replace(x.regExp, "c")`,
    changes: ["sticky.lastIndex = x.regExp.lastIndex = { valueOf: () => 0 }"],
};

raceHotCode(groups);
