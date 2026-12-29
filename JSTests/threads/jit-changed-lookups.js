//@ slow!
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useFTLJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--thresholdForJITAfterWarmUp=20", "--thresholdForOptimizeAfterWarmUp=60", "--thresholdForOptimizeAfterLongWarmUp=60", "--thresholdForFTLOptimizeAfterWarmUp=200")
//@ requireOptions("-e", "globalThis.hasWeakMemoryOrder=true") if $architecture != "x86_64"
load("./resources/harness.js", "caller relative");

// Optimized code folds what a lookup finds, or that it finds nothing. Once a thread has seen that another one has changed that, it has to see it everywhere.

const kinds = {
    // Both threads may add it. Whoever comes second finds the other's structure.
    method: id => `
        class Base${id} { }
        class Derived${id} extends Base${id} { }
        const object${id} = new Derived${id};
        (() => {
            function call(ready) {
                if (!ready)
                    return object${id}.added === undefined ? 0 : 1;
                if (!("added" in Base${id}.prototype))
                    Base${id}.prototype.added = () => 2;
                return object${id}.added();
            }
            return { call };
        })()`,
    // Only one adds it. The other one looks by a way that is never folded, and then by one that is.
    found: id => `
        class Base${id} { }
        class Derived${id} extends Base${id} { }
        const object${id} = new Derived${id};
        (() => {
            const peek = () => Base${id}.prototype.added;
            noDFG(peek);
            function call(ready) {
                const wasFound = peek() !== undefined;
                const value = object${id}.added;
                if (wasFound && value === undefined)
                    throw new Error("lost a property that had been found");
                return value === undefined ? 0 : 2;
            }
            return { call, change() { Base${id}.prototype.added = 2; } };
        })()`,
    // Optimized code takes the prototype from any structure, and no lock. The fold has passed the object whose prototype changes.
    prototype: id => `
        const first${id} = { value: 0 };
        const second${id} = { value: 2 };
        const middle${id} = Object.create(first${id});
        const object${id} = Object.create(middle${id});
        (() => {
            const objects = [middle${id}, { }, { a: 1 }, [], middle${id}, Object.create(null), middle${id}, () => { }];
            let next = 0;
            function call() {
                // It does not know which object this is.
                const prototype = Object.getPrototypeOf(objects[next++ & 7]);
                const value = object${id}.value;
                if (prototype === second${id} && value !== 2)
                    throw new Error("got a value from a prototype that had been replaced");
                return value;
            }
            return { call, change() { Object.setPrototypeOf(middle${id}, second${id}); } };
        })()`,
};

let id = 0;
let optimized = 0;
for (const source of Object.values(kinds)) {
    for (let round = 0; round < 400; round++) {
        const { call, change } = loadString(source(id++));
        noInline(call);
        const state = { warm: 0, go: 0 };
        const run = () => {
            for (let i = 0; i < 1e6 && !numberOfDFGCompiles(call); i++)
                call(false);
            const isOptimized = numberOfDFGCompiles(call) > 0;
            Atomics.add(state, "warm", 1);
            while (!(hasWeakMemoryOrder ? Atomics.load(state, "go") : state.go))
                call(false);
            shouldBe(call(true), 2);
            return isOptimized;
        };
        const threads = [new Thread(run), new Thread(run)];
        while (Atomics.load(state, "warm") < threads.length)
            Atomics.wait(state, "go", 0, 0.05);
        if (change) {
            for (let i = round; i--;)
                Atomics.load(state, "warm");
            change();
        }
        if (hasWeakMemoryOrder)
            Atomics.store(state, "go", 1);
        else
            state.go = 1;
        optimized += threads.filter(thread => thread.join()).length;
    }
}
assert(optimized > id, `only ${optimized} of ${2 * id} ran optimized code`);
