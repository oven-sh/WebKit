//@ memoryHog!
//@ skip if $architecture == "arm"
//@ runDefault

function getLongRopeString() {
    let rope = "";
    for (let i = 0; i < 20000; ++i)
        rope += "a";
    return rope;
}

// Where the footprint is the resident set, it includes the shell's own code,
// many times what this test needs: count only what the test adds.
let footprintAtStart = MemoryFootprint().current;

let string = getLongRopeString();

let result = [];
for (let i = 0; i < string.length; i += 5)
    result.push(string.slice(i, i + 5));

let growth = MemoryFootprint().peak - footprintAtStart;
if (growth > 14000000)
    throw new Error("This test used to use ~7000000 but is now using " + growth);

