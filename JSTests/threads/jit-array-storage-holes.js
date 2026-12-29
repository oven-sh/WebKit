//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

const ways = ["return a.push(v);", "a[i] = v; return a.length;"];

// It has one element, and room for more.
const makerOf = realm => realm.Function("const array = [0, 1, 2]; array.length = 1; return array;");

function test(indexingMode, make) {
    const [push, put] = ways.map(body => optimized("a, v, i", body, func => func(make(), { }, 1)));

    const holey = make();
    shouldBe(put(holey, "last", 2), 3);
    shouldBe(put(holey, "filled", 1), 3);
    shouldBe(String(holey), "0,filled,last");

    for (const add of [push, put]) {
        // The elements are counted, or a growth would find the array sparse.
        const array = make();
        while (add(array, 7, array.length) < 2000)
            assert(array.length % 20 || /vector length: (\d+)/.exec(describeArray(array))[1] >= array.length);
        shouldBe($vm.indexingMode(array), indexingMode);

        // An old array is remembered.
        for (let index = 2000; index < 2002; ++index) {
            edenGC();
            (() => add(array, { index }, index))();
            edenGC();
            Array.from({ length: 2000 }, () => ({ index: -1 }));
            shouldBe(array[index].index, index);
        }
    }

    const pushMany = array => {
        for (let turn = 0; turn < 2000; ++turn)
            push(array, 7, 0);
    };
    race(10, make, pushMany, (array, turn) => turn || pushMany(array), array => {
        shouldBe(array.length, 4001);
        shouldBe($vm.indexingMode(array), indexingMode);
    });

    for (const add of [push, put]) {
        for (const close of [Object.freeze, Object.seal, Object.preventExtensions, array => Object.defineProperty(array, "length", { writable: false })]) {
            const closed = close(make());
            shouldThrow(() => add(closed, 1, 1), TypeError);
            shouldBe(1 in closed, false);
        }
    }
    const restricted = new Thread(() => Thread.restrict(make())).join();
    shouldThrow(() => put(restricted, 1, 1), ConcurrentAccessError);
}

// In each of these ways, a setter gets in front of the holes while the code stays. Some cannot be undone, so each has its own realm.
let seen;
const withSetter = object => Object.defineProperty(object, 1, { set(value) { seen = value; } });
for (const intercept of [
    (realm, arrays) => arrays.forEach(array => Object.setPrototypeOf(array, withSetter(realm.Object.create(realm.Array.prototype)))),
    realm => Object.setPrototypeOf(realm.Array.prototype, withSetter(new realm.Object)),
    realm => withSetter(realm.Array.prototype),
    realm => withSetter(realm.Object.prototype),
]) {
    const realm = createGlobalObject();
    $vm.haveABadTime(realm);
    const make = makerOf(realm);
    const samples = [make(), Object.assign(make(), { other: "structure" })];
    const adders = ["a.push(v)", "a[1] = v"].map(body => {
        const add = realm.Function("currentTier", `return (a, v) => (${body}, currentTier());`)(realm.$vm.currentTier);
        noInline(add);
        let turn = 0;
        shouldReachTier(body, () => {
            const array = samples[turn++ % 2];
            array.length = 1;
            return add(array, "lost");
        });
        return add;
    });

    const arrays = [make(), make()];
    new Thread(intercept, realm, arrays).join();
    arrays.forEach((array, way) => {
        adders[way](array, `found ${way}`);
        shouldBe(seen, `found ${way}`);
        shouldBe(Object.hasOwn(array, 1), false);
    });
    shouldBe(String(arrays.map(array => array.length)), "2,1");
}

const make = makerOf(globalThis);
test("ArrayWithArrayStorage", () => {
    const array = make();
    ensureArrayStorage(array);
    // Otherwise a growth gives it a dense shape again.
    array.name = "named";
    return array;
});
$vm.haveABadTime(globalThis);
test("ArrayWithSlowPutArrayStorage", make);
