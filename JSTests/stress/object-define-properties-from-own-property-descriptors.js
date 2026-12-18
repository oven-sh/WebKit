// Object.getOwnPropertyDescriptors() and Object.defineProperties() have ways of their own for ordinary objects. They have to
// do what the same steps do for one property at a time.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${String(expected)}, got ${String(actual)}`);
}

function shouldHaveSameProperties(actual, expected, message) {
    const keys = Reflect.ownKeys(actual);
    const expectedKeys = Reflect.ownKeys(expected);
    shouldBe(keys.length, expectedKeys.length, `${message}: number of keys`);
    for (let i = 0; i < keys.length; ++i) {
        shouldBe(keys[i], expectedKeys[i], `${message}: key ${i}`);
        const descriptor = Object.getOwnPropertyDescriptor(actual, keys[i]);
        const expectedDescriptor = Object.getOwnPropertyDescriptor(expected, keys[i]);
        const members = Object.keys(descriptor);
        shouldBe(members.join(), Object.keys(expectedDescriptor).join(), `${message}: members of ${String(keys[i])}`);
        for (const member of members)
            shouldBe(Object.is(descriptor[member], expectedDescriptor[member]), true, `${message}: ${member} of ${String(keys[i])}`);
    }
    shouldBe(Object.isExtensible(actual), Object.isExtensible(expected), `${message}: extensible`);
    shouldBe(Object.getPrototypeOf(actual), Object.getPrototypeOf(expected), `${message}: prototype`);
}

function describeOneByOne(source) {
    const descriptors = {};
    for (const key of Reflect.ownKeys(source))
        Object.defineProperty(descriptors, key, { value: Object.getOwnPropertyDescriptor(source, key), writable: true, enumerable: true, configurable: true });
    return descriptors;
}

function defineOneByOne(target, descriptors) {
    for (const key of Reflect.ownKeys(descriptors)) {
        if (Object.prototype.propertyIsEnumerable.call(descriptors, key))
            Object.defineProperty(target, key, descriptors[key]);
    }
    return target;
}

function outcome(callback) {
    try {
        return { value: callback() };
    } catch (error) {
        return { error: error.constructor };
    }
}

const symbol = Symbol("symbol");
const getter = function () { return this.a; };
const setter = function (value) { this.a = value; };
const prototype = { inherited: 1, set a(value) { throw new Error("a setter of the prototype ran"); } };

const sources = {
    empty: () => ({}),
    plain: () => ({ a: 1, b: "two", c: undefined, d: null, e: NaN }),
    symbolsBetween: () => ({ a: 1, [symbol]: 2, b: 3, [Symbol.iterator]: 4, c: 5 }),
    indexed: () => ({ b: 1, 1: 2, a: 3, 0: 4 }),
    accessors: () => ({ a: 1, get b() { return 2; }, set c(value) { }, get d() { return 3; }, set d(value) { } }),
    attributes: () => Object.defineProperties({}, {
        hidden: { value: 1, writable: true, configurable: true },
        fixed: { value: 2, enumerable: true },
        nothing: { value: 3 },
        read: { get: getter, enumerable: true },
        written: { set: setter, configurable: true },
        a: { get: getter, set: setter },
    }),
    frozen: () => Object.freeze({ a: 1, get b() { return 1; } }),
    sealed: () => Object.seal({ a: 1, b: 2 }),
    nullPrototype: () => Object.assign(Object.create(null), { a: 1, b: 2 }),
    ownProto: () => JSON.parse('{ "a": 1, "__proto__": { "x": 1 }, "constructor": 2 }'),
    deleted: () => { const object = { a: 1, b: 2, c: 3 }; delete object.b; object.b = 4; return object; },
    many: () => { const object = {}; for (let i = 0; i < 200; ++i) object["name" + i] = i; return object; },
    instance: () => new (class { a = 1; #b = 2; c = 3; get b() { return this.#b; } }),
    array: () => [1, , 3],
    functionWithField: () => Object.assign(function named(a, b) { }, { a: 1 }),
    proxy: () => new Proxy({ a: 1, b: 2 }, {}),
};

const targets = {
    empty: () => ({}),
    nullPrototype: () => Object.create(null),
    withPrototype: () => Object.create(prototype),
    filled: () => ({ z: 1, a: 2, b: 3 }),
    emptied: () => { const object = { a: 1 }; delete object.a; return object; },
    notExtensible: () => Object.preventExtensions({}),
    frozen: () => Object.freeze({ a: 1 }),
    fixedName: () => Object.defineProperty({}, "a", { value: 1 }),
    array: () => [],
    functionTarget: () => () => { },
};

for (let round = 0; round < 60; ++round) {
    for (const [sourceName, makeSource] of Object.entries(sources)) {
        const source = makeSource();
        const descriptors = Object.getOwnPropertyDescriptors(source);
        const expectedDescriptors = describeOneByOne(source);
        shouldBe(Reflect.ownKeys(descriptors).map(String).join(), Reflect.ownKeys(expectedDescriptors).map(String).join(), `${sourceName}: described keys`);
        for (const key of Reflect.ownKeys(descriptors))
            shouldHaveSameProperties(descriptors[key], expectedDescriptors[key], `${sourceName}: descriptor of ${String(key)}`);

        for (const [targetName, makeTarget] of Object.entries(targets)) {
            const name = `${sourceName} onto ${targetName}`;
            const target = makeTarget();
            const expectedTarget = makeTarget();
            const actual = outcome(() => Object.defineProperties(target, Object.getOwnPropertyDescriptors(source)));
            const expected = outcome(() => defineOneByOne(expectedTarget, describeOneByOne(source)));
            shouldBe(actual.error, expected.error, `${name}: error`);
            if (!actual.error)
                shouldBe(actual.value, target, `${name}: result`);
            shouldHaveSameProperties(target, expectedTarget, name);
        }

        const copy = outcome(() => Object.create(prototype, Object.getOwnPropertyDescriptors(source)));
        const expectedCopy = outcome(() => defineOneByOne(Object.create(prototype), describeOneByOne(source)));
        shouldBe(copy.error, expectedCopy.error, `${sourceName} by Object.create(): error`);
        if (!copy.error)
            shouldHaveSameProperties(copy.value, expectedCopy.value, `${sourceName} by Object.create()`);
    }
}

// Descriptors that are not whole, and one that is wrong behind others that are right: nothing may be defined then.
{
    const object = Object.defineProperties({}, { a: {}, b: { value: 1 }, c: { get: undefined }, d: { writable: true } });
    shouldHaveSameProperties(object, defineOneByOne({}, { a: {}, b: { value: 1 }, c: { get: undefined }, d: { writable: true } }), "descriptors that are not whole");

    const target = {};
    let error;
    try {
        Object.defineProperties(target, { a: { value: 1 }, b: { get: 1 } });
    } catch (caught) {
        error = caught;
    }
    shouldBe(error instanceof TypeError, true, "a wrong descriptor throws");
    shouldBe(Reflect.ownKeys(target).length, 0, "a wrong descriptor defines nothing");
}
