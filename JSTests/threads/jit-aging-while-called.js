//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0", "--forceCodeBlockToJettisonDueToOldAge=1", "--scribbleFreeCells=1")
//@ runThreadsWithJIT
load("./resources/harness.js", "caller relative");

// Each full collection drops the functions that no thread is in, while their callers keep running.
const plain = x => x + 1;
const few = [x => x + 1, (x, missing) => x + 1];
const many = Array.from({ length: 24 }, (_, index) => new Function("x", `return x + 1; // ${index}`));
const bound = ((step, x) => x + step).bind(null, 1);
const proxy = new Proxy({ }, { get: (_, key) => +key + 1 });
const adder = step => x => x + step;
const oldClosure = adder(1);
const onDigits = digits => +digits + 1;
class Box {
    constructor(x) { this.x = x; }
    get next() { return this.x + 1; }
}
function* counter() {
    for (let x = 0; ; ++x)
        yield () => x + 1;
}
function fail(x) {
    throw Object.assign(new Error, { next: x + 1 });
}
async function later(x) {
    return await x + 1;
}

const state = { turns: 0, isOver: false };
async function work() {
    const counting = counter();
    let error;
    for (let x = 0; !Atomics.load(state, "isOver"); ++x) {
        shouldBe(plain(x) + few[x % 2](x) + many[x % 24](x) + bound(x) + oldClosure(x) + adder(1)(x) + new Box(x).next + counting.next().value(), 8 * (x + 1));
        if (x % 64)
            continue;
        shouldBe(proxy[x] + +String(x).replace(/\d+/g, onDigits) + await later(x) + await Promise.resolve(x).then(plain), 4 * (x + 1));
        assert(!error || error.stack.includes("fail"));
        try {
            fail(x);
        } catch (thrown) {
            error = thrown;
        }
        Atomics.add(state, "turns", 1);
        if (x % 1024 === 512)
            Atomics.wait(state, "isOver", false, 1);
    }
}

const threads = Array.from({ length: 3 }, () => new Thread(() => work().finally(() => Atomics.store(state, "isOver", true))));
let drops = 0;
for (let round = 0; (round < 10 + testLoopCount / 500 || !drops) && !Atomics.load(state, "isOver"); ++round) {
    for (const wanted = state.turns + 1 + round % 20 * 4; Atomics.load(state, "turns") < wanted && !Atomics.load(state, "isOver");)
        shouldBe(plain(round), round + 1);
    fullGC();
    drops += many.filter(func => $vm.profilesFor(func) === undefined).length;
    assert(drops || round < 1000, "no code is dropped");
}
Atomics.store(state, "isOver", true);
asyncTest(() => Promise.all(threads.map(thread => thread.asyncJoin())));
