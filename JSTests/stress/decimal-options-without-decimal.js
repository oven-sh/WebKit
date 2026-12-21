//@ runDefault("--useDecimalLiterals=1")
// The option does nothing without useDecimal.

function shouldBe(actual, expected, what = "") {
    if (!Object.is(actual, expected))
        throw new Error(`${what} bad value: ${String(actual)}, expected ${String(expected)}`);
}

function errorOf(func) {
    try {
        func();
    } catch (error) {
        return error.name;
    }
    return "none";
}

shouldBe("Decimal" in globalThis, false);
shouldBe(errorOf(() => Function("1m")), "SyntaxError");
