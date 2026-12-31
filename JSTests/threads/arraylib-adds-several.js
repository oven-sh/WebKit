//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useImportDefer=1")
load("./resources/harness.js", "caller relative");

// With threads an array gets its new shape and length before several elements are added. jit-elements-long-steps.js has the race.
const shapes = {
    Undecided: () => Reflect.construct(Array, []),
    Int32: () => Reflect.construct(Array, [1]).fill(1),
    Double: () => Reflect.construct(Array, [1]).fill(1.5),
};
const changes = [
    [(array, item) => array.push(2, 3, 4, item, 5), (old, added) => [...old, ...added]],
    [(array, item) => array.unshift(2, 3, 4, item, 5), (old, added) => [...added, ...old]],
    [(array, item) => array.splice(0, 0, 2, 3, 4, item, 5), (old, added) => [...added, ...old]],
];

for (const [shape, make] of Object.entries(shapes)) {
    noDFG(make);
    shouldBe($vm.indexingMode(make()), "ArrayWith" + shape);
    for (const [change, model] of changes) {
        for (const item of [6, 6.5, NaN, "x", undefined]) {
            const array = make();
            change(array, item);
            const expected = model(make(), [2, 3, 4, item, 5]);
            assert(array.length === expected.length && expected.every((value, index) => index in array && Object.is(value, array[index])), `${change} with ${item}`);
        }
        for (const close of [Object.preventExtensions, Object.freeze])
            shouldThrow(() => change(close(make()), "x"), TypeError);
    }
}

// A hole takes the value that it inherits along.
const inheriting = () => Object.setPrototypeOf([1, , 3, ,], [, "a", , , "b", "c"]);
const entriesAfter = change => {
    const array = inheriting();
    change(array);
    return `${Object.entries(array).join(" ")} of ${array.length}`;
};
shouldBe(entriesAfter(array => array.push(7, 8)), "0,1 2,3 4,7 5,8 of 6");
shouldBe(entriesAfter(array => array.unshift(7, 8)), "0,7 1,8 2,1 3,a 4,3 of 6");
shouldBe(entriesAfter(array => array.splice(0, 1, 7, 8, 9)), "0,7 1,8 2,9 3,a 4,3 of 6");

{
    const prototype = function () { return arguments; }("p", "q");
    for (const add of [array => [].unshift.call(array, 0), array => [].splice.call(array, 0, 0, 0)]) {
        const array = Object.setPrototypeOf(Reflect.construct(Array, [2]), prototype);
        shouldBe($vm.indexingMode(array), "ArrayWithUndecided");
        add(array);
        shouldBe(Object.values(array).join(), "0,p,q");
    }
}

// The length stays if the first move throws.
function shouldKeepLength(prototype, adjust = array => array) {
    const array = adjust(Object.setPrototypeOf([1, 2, ,], prototype));
    shouldThrow(() => Array.prototype.unshift.call(array, 7, 8), TypeError);
    shouldBe(array.length, 3);
}
asyncTest(async () => {
    shouldKeepLength([0], Object.preventExtensions);
    shouldKeepLength(Object.setPrototypeOf([0], await import.defer("./resources/throws-type-error.js")));
    shouldKeepLength({ get 2() { throw new TypeError; } });
    for (const exotic of [function () { return arguments; }(0, 1, 2), new String("p")])
        shouldKeepLength(Object.defineProperty(exotic, 2, { get() { throw new TypeError; } }));
});
