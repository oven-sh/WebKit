//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// The change comes while this thread is in the loop, which says so in the second element.
function changeWhileLooping(view, change, loop) {
    view[1] = 0;
    const other = new Thread(() => {
        while (!Atomics.load(view, 1)) { }
        return change(view);
    });
    loop();
    return other.join();
}
const loopWhile = (view, test) => `for (let i = 0; ${test} && i < 3; i += step) ${view}[1] = 1;`;

// This comes first, since no view is folded once one has been detached.
const constantView = new Int32Array(new ArrayBuffer(32));
const waitForConstant = optimized("step", loopWhile("constantView", "constantView[0] === 0"), func => func(1));
changeWhileLooping(constantView, view => view.buffer.transfer(), () => waitForConstant(0));

let published = 0;
const fixed = () => new Int32Array(8);
const resizable = () => new Int32Array(new ArrayBuffer(32, { maxByteLength: 64 }));
for (const [make, test, change] of [
    [fixed, "view[0] === 0", view => view[0] = 1],
    [fixed, "view[0] === 0", view => view.buffer.transfer()],
    [fixed, "view.length", view => view.buffer.transfer()],
    [resizable, "view[7] === 0", view => view.buffer.resize(8)],
]) {
    const view = make();
    const wait = optimized("view, step", loopWhile("view", test), func => func(view, 1));
    changeWhileLooping(view, change, () => wait(view, 0));
}

const bufferOf = optimized("view", "return view.buffer;", func => func(fixed()));
const view = fixed();
shouldBe(new Thread(() => view.buffer).join(), bufferOf(view));

// Atomics order the reads of other places.
const isOrdered = optimized("view", "const before = published; return Atomics.load(view, 0) <= published && before >= 0;", func => func(view, published = 1));
const writer = new Thread(() => {
    for (let i = 1; i <= 10 * testLoopCount; ++i)
        Atomics.store(view, 0, published = i);
});
while (view[0] < 10 * testLoopCount)
    assert(isOrdered(view));
writer.join();

// They are synchronization points, behind which another thread's lastIndex shows.
function testLastIndex(holder, key) {
    const load = optimized("holder, key", "return Atomics.load(holder, key);", func => func(holder, key));
    const state = { step: 0, regExp: /a/g };
    const other = new Thread(() => {
        while (state.step !== 1) { }
        Atomics.load(state, "step");
        state.regExp.lastIndex = 2;
        Atomics.store(state, "step", 2);
    });
    state.regExp.lastIndex = 1;
    state.step = 1;
    while (state.step !== 2) { }
    shouldBe(state.regExp.lastIndex, 1);
    load(holder, key);
    shouldBe(state.regExp.lastIndex, 2);
    other.join();
}
noDFG(testLastIndex);
testLastIndex(view, 0);
testLastIndex(new BigInt64Array(1), 0);
testLastIndex({ name: 0 }, "name");

const useProperty = optimized("object, value", `return [Atomics.store(object, "name", value), Atomics.compareExchange(object, "name", value, 1.5), Atomics.add(object, "name", 1), object.name];`, func => func({ name: 0 }, "text"));
shouldBe(useProperty({ name: 0 }, "text").join(), "text,text,1.5,2.5");

// A view that is made from an array has its elements of one moment.
const copy = optimized("array", "return new Int32Array(array);", func => func(filled(2, 2)));
race(4, () => filled(2, 2), array => {
    for (let i = 0; i < testLoopCount; ++i)
        i % 2 ? array.splice(0, 8, 2, 2) : array.splice(0, 2, 8, 8, 8, 8, 8, 8, 8, 8);
}, array => assert(copy(array).every((value, _, view) => value === view.length)));
