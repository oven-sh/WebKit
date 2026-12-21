//@ runDefault("--useDecimal=1", "--useDecimalLiterals=1")
// A sign does not go over the digits. If each did, this would take many minutes.

const number = "1." + "0".repeat(4000000) + "m";
for (const [signs, expected] of [[100000, "1"], [100001, "-1"]]) {
    const actual = eval("- ".repeat(signs) + number).toString();
    if (actual !== expected)
        throw new Error(`bad value: ${actual}, expected ${expected}`);
}
