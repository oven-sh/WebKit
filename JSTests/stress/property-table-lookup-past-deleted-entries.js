//@ runDefault

// The first loop leaves freed tables, so the later ones are in memory that was written to. Each lookup of a key that is
// not in the table goes past the deleted slots in its way, up to an empty one. A frozen object has a copy of the
// table of the object it was, with the deleted entries.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: got ${actual}, expected ${expected}`);
}

function check(count) {
    const names = Array.from({ length: count }, (_, index) => "k" + index);
    const absent = Array.from({ length: count }, (_, index) => "absent" + index);
    function build() {
        const object = {};
        for (let index = 0; index < count; index++)
            object[names[index]] = index;
        return object;
    }
    function checkObject(object, has, message) {
        const expectedKeys = names.filter((_, index) => has(index));
        shouldBe(Object.keys(object).join(), expectedKeys.join(), `${message}, keys of ${count}`);
        for (let index = 0; index < count; index++) {
            shouldBe(object[names[index]], has(index) ? index : undefined, `${message}, ${names[index]} of ${count}`);
            shouldBe(names[index] in object, has(index), `${message}, ${names[index]} in ${count}`);
            shouldBe(absent[index] in object, false, `${message}, ${absent[index]} in ${count}`);
        }
    }

    for (let round = 0; round < 3; round++) {
        const freed = build();
        for (let index = 0; index < count; index += 2)
            delete freed[names[index]];
    }
    gc();

    const object = build();
    checkObject(object, () => true, "as built");

    // One deleted entry: the table is not built again.
    delete object[names[1]];
    checkObject(object, index => index !== 1, "one deleted");

    // The same keys in a table that grew on its own.
    const copy = Object.assign({}, object);
    checkObject(copy, index => index !== 1, "assigned");

    // A copy of a table with two deleted entries.
    const frozen = build();
    delete frozen[names[1]];
    delete frozen[names[2]];
    Object.freeze(frozen);
    checkObject(frozen, index => index !== 1 && index !== 2, "frozen");
    shouldBe(Object.isFrozen(frozen), true, `frozen ${count}`);

    // Enough deleted entries, and the table is built again without them.
    for (let index = 0; index < count; index += 2)
        delete object[names[index]];
    checkObject(object, index => index % 2 === 1 && index !== 1, "half deleted");

    // An entry that is added after the deleted ones, and one more deleted.
    object[names[0]] = 0;
    delete object[names[3]];
    shouldBe(object[names[0]], 0, `added again in ${count}`);
    shouldBe(names[3] in object, false, `deleted after in ${count}`);
    shouldBe(Object.keys(object).at(-1), names[0], `last key of ${count}`);
    for (let index = 0; index < count; index++)
        shouldBe(absent[index] in object, false, `after all, ${absent[index]} in ${count}`);
}

for (const count of [1, 8, 9, 100, 127, 128, 129, 300, 600, 5000, 12000])
    check(count);
