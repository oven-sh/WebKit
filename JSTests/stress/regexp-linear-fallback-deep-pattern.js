//@ skip if $buildType == "debug" or $asan
//@ runDefault("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1")

// The racer has the stack for a pattern that takes most of its owner's.

function deepestRegExp(open, depth) {
    try {
        const regExp = new RegExp(`(?:a+)+b|!|${open.repeat(depth)}${")".repeat(depth)}`);
        regExp.exec("aa!");
        return regExp;
    } catch {
        return deepestRegExp(open, depth * 3 >> 2);
    }
}

for (const open of ["(?:x", "(?=x"]) {
    if (deepestRegExp(open, 24000).exec("a".repeat(60) + "!")?.[0] !== "!")
        throw new Error(`${open} did not match`);
}
