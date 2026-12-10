// The walker's stack of states outgrows its inline capacity.
for (const depth of [16, 20, 100, 1000]) {
    const text = "[1,".repeat(depth) + "[1]" + "]".repeat(depth);
    let nested = JSON.parse(text);
    const result = JSON.parse("[0,1]", function (key, value) {
        if (nested)
            this[1] = nested;
        nested = null;
        return value;
    });
    if (JSON.stringify(result) !== `[0,${text}]`)
        throw new Error(`wrong result at depth ${depth}`);
}
