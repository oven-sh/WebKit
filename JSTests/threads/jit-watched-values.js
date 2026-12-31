//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useFTLJIT=1", "--thresholdForJITAfterWarmUp=20", "--thresholdForOptimizeAfterWarmUp=60", "--thresholdForOptimizeAfterLongWarmUp=60", "--thresholdForFTLOptimizeAfterWarmUp=200", "--fireNoThreadsWatchpointAtStart=1")
//@ requireOptions("-e", "globalThis.hasWeakMemoryOrder=true") if $architecture != "x86_64"
load("./resources/harness.js", "caller relative");

// Optimized code folds values that have not changed. One thread changes such a value and then says so. A thread that has
// seen that must not get the old value any more, whether it is running the code, entering it, or in a call that it makes.

const loop = expression => `
    function peek() { ${expression}; return value; }
    function call(state, a, b) {
        for (let i = 0; i < 4; i++) {
            // Most of the time is spent here, where the thread does not poll. What is written then is found by nothing but the code itself.
            if (a === b)
                throw new Error("equal");
            const written = ${hasWeakMemoryOrder ? "Atomics.load(state.words, 0)" : "state.written"};
            // A call polls.
            const seen = state.peeks ? peek() : 0;
            ${expression};
            if (value < written)
                throw new Error(state.kind + ": read " + value + " after " + written + " had been written");
            if (value < seen)
                throw new Error(state.kind + ": read " + value + " after " + seen + " had been read");
        }
    }`;

const kinds = {
    globalVariable: id => `
        let variable${id} = 0;
        (() => {
            ${loop(`const value = variable${id}`)}
            return { call, peek, write(value) { variable${id} = value; } };
        })()`,
    closureVariable: id => `
        (() => {
            let variable = 0; // ${id}
            ${loop("const value = variable")}
            return { call, peek, write(value) { variable = value; } };
        })()`,
    propertyOfConstant: id => `
        const object${id} = { name${id}: 0, property: 0 };
        (() => {
            ${loop(`const value = object${id}.property`)}
            return { call, peek, write(value) { object${id}.property = value; } };
        })()`,
    method: id => `
        class Class${id} { read() { return 0; } }
        const instance${id} = new Class${id};
        (() => {
            ${loop(`const value = instance${id}.read()`)}
            return { call, peek, write(value) { Class${id}.prototype.read = eval("() => " + value); } };
        })()`,
    missingMethod: id => `
        class Base${id} { read() { return 0; } }
        class Derived${id} extends Base${id} { }
        const instance${id} = new Derived${id};
        (() => {
            ${loop(`const value = instance${id}.read()`)}
            return { call, peek, write(value) { Derived${id}.prototype.read = eval("() => " + value); } };
        })()`,
    getter: id => `
        class Getter${id} { get property() { return 0; } }
        const instance${id} = new Getter${id};
        (() => {
            ${loop(`const value = instance${id}.property`)}
            return { call, peek, write(value) { Object.defineProperty(Getter${id}.prototype, "property", { get: eval("() => " + value), configurable: true }); } };
        })()`,
    iterationProtocol: id => `
        class List${id} extends Array { }
        const list${id} = List${id}.of(0);
        (() => {
            ${loop(`const [value] = list${id}`)}
            return { call, peek, write(value) { List${id}.prototype[Symbol.iterator] = function* () { yield value; }; } };
        })()`,
};

// Compared from either end.
const [a, b] = ["a", "b"].map(middle => "-".repeat(20000) + middle + "-".repeat(20000));
const rounds = 25;
const readers = 3;
let tiersReached = 0;
let id = 0;

for (const [kind, source] of Object.entries(kinds)) {
    for (let round = 0; round < rounds; round++) {
        const { call, peek, write } = loadString(source(id++));
        noDFG(peek);
        const state = { kind, warm: 0, written: 0, words: new Int32Array(1), done: 0, peeks: round % 4 < 1 };
        const threads = Array.from({ length: readers }, (_, index) => new Thread(() => {
            // Half of the rounds go on until the highest tier has had time to compile it.
            for (let calls = 0; calls < 10000 && (!numberOfDFGCompiles(call) || (round % 2 && calls < 3000)); calls++)
                call(state, a, b);
            Atomics.add(state, "warm", 1);
            while (!Atomics.load(state, "done"))
                call(state, a, b);
            shouldBe(peek(), 3);
            return numberOfDFGCompiles(call) > 0;
        }));
        while (Atomics.load(state, "warm") < readers)
            Atomics.wait(state, "written", 0, 0.1);
        for (let value = 1; value <= 3; value++) {
            write(value);
            if (hasWeakMemoryOrder)
                Atomics.store(state.words, 0, value);
            else
                state.written = value; // An atomic store to a property takes longer than a reader takes to its next poll.
            for (let i = round * 10; i--;)
                Atomics.load(state, "written");
        }
        Atomics.store(state, "done", 1);
        tiersReached += threads.filter(thread => thread.join()).length;
    }
}

assert(tiersReached > id * readers / 2, `only ${tiersReached} readers ran optimized code`);
