//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

var globalVariable = 0;
let globalLexical = 0;
globalVariable = globalLexical = globalThis.globalProperty = 1;

// Each makes a function that returns its argument in a roundabout way.
const paths = {
    variables() {
        let outer = 0;
        outer++;
        return (() => {
            let inner = 0;
            inner++;
            return value => {
                let own = value + 1;
                (() => own -= outer * inner * globalVariable * globalLexical * globalProperty)();
                return own;
            };
        })();
    },
    "nested calls"() {
        const up = value => value + 1;
        const down = value => up(value) - 2;
        return value => up(down(value));
    },
    "direct calls"() {
        "use strict";
        const callee = (value, missing) => missing ?? value;
        const tail = value => callee(value);
        function Box(value) { this.value = value; }
        [callee, tail, Box].forEach(func => noInline(func));
        return value => new Box(tail(callee(value))).value;
    },
    "many callees"() {
        const callees = Array.from({ length: 12 }, (_, index) => new Function("value", `return value // ${index}`));
        return value => callees[(value | 0) % 12](value);
    },
    exceptions() {
        const raise = value => { throw value; };
        const object = { set property(value) { raise(value); } };
        noInline(raise);
        return value => {
            try {
                object.property = value;
            } catch (thrown) {
                return thrown;
            }
        };
    },
    "native getters"() {
        const flags = Object.getOwnPropertyDescriptor(RegExp.prototype, "global");
        const objects = [$vm.createDOMJITGetterComplexObject(), $vm.createDOMJITGetterComplexObject(), Object.defineProperty({ }, "customGetter", flags), { customGetter: 0 }];
        objects[1].enableException();
        return value => {
            try {
                return objects[value & 3].customGetter, value + 1 & 2 ? -1 : value;
            } catch {
                return value;
            }
        };
    },
    allocations() {
        const keep = (...cells) => cells;
        noInline(keep);
        return value => {
            const [array, bound, map, view, generator] = keep([value, value], keep.bind(null, value), new Map, new Float64Array(2), (function* () { yield value; })(), new Set, /a/, new String("a"));
            view[1] = map.set(0, bound()[0]).get(0);
            return array[1] + view[1] - generator.next().value;
        };
    },
    "scratch buffers"() {
        return new Function("value", `const array = []; array.push(${"value, ".repeat(200)}); return [${"value, ".repeat(200)} ...array][399];`);
    },
    caches() {
        const make = value => ({ ["p" + (value | 0) % 20]: 0, value });
        noInline(make);
        return value => {
            const object = make(value), key = "p" + (value | 0) % 20;
            object[key] = object.value;
            object.other = object[key];
            assert(key in object && "other" in object && object.hasOwnProperty(key) && object instanceof Object && delete object[key] && delete object.value);
            return object.other;
        };
    },
};

let copies = 0;
function makeCaller(makePath)
{
    const func = (0, eval)(`(path => (isTaken, value) => {
        if (isTaken && path(value) !== value)
            return -1;
        return +currentTier();
    })(Object.values({ ${makePath} })[0]()) // ${++copies}`);
    noInline(func);
    return func;
}

function onThread(func)
{
    const started = new Latch;
    const thread = new Thread(() => (started.open(), func()));
    started.wait();
    return thread.join();
}

// So that the profiles are complete, and the code lasts.
function settle(what, call)
{
    let turn = 0;
    while (turn < 3000)
        checkedTier(call(turn++));
    shouldReachTier(what, () => call(turn++), 100000);
}

function take(what, func, call)
{
    shouldReachTier(what, call, 100000);
    if (requiredTier >= 2 && jscOptions().useSharedOptimizedCode)
        assert($vm.runsTakenCode(func), `${what} was compiled again`);
}

function makeBarrier(count)
{
    const latch = new Latch, state = { count };
    return () => Atomics.sub(state, "count", 1) === 1 ? latch.open() : latch.wait();
}

// The Threads have never been down the path when they get its optimized code. A double then makes it exit.
for (const [what, makePath] of Object.entries(paths)) {
    const func = makeCaller(makePath);
    onThread(() => func(false, 0));
    settle(what, turn => func(!!(turn & 3), turn & 0xff));
    const haveAllTaken = makeBarrier(4);
    inParallel(4, id => {
        try {
            take(what, func, () => func(false, 0));
        } finally {
            haveAllTaken();
        }
        for (let i = 0; i < 600; ++i) {
            checkedTier(func(true, id * 1000 + (i < 300 ? i : i + 0.5)));
            if (!id && !(i % 200))
                fullGC();
        }
    });
}

// Only the original has the watchpoint, and its VM has stopped calling the function.
{
    const [read, write] = (() => {
        let folded = 1;
        return [expected => folded === expected ? +currentTier() : -1, value => folded = value];
    })();
    noInline(read);
    const isInstalledBehindPoll = () => $vm.runsTakenCode(read);
    noInline(isInstalledBehindPoll);
    onThread(() => read(1));
    settle("a folded variable", () => read(1));
    const haveAllTaken = makeBarrier(4), isWritten = makeBarrier(4), haveAllLooked = makeBarrier(4);
    inParallel(4, id => {
        try {
            take("a folded variable", read, () => read(1));
        } finally {
            haveAllTaken();
            if (!id) {
                fullGC();
                write(2);
            }
            isWritten();
        }
        // Only one, since a few calls can lead to new code.
        const tier = id === 1 ? read(2) : 0;
        const isInstalled = isInstalledBehindPoll();
        haveAllLooked();
        checkedTier(tier);
        assert(!isInstalled, "it is still installed");
        shouldReachTier("a changed variable", () => read(2), 100000);
    });
}
