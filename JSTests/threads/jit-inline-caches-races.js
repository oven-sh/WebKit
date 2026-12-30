//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useAccessInlining=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");

// The object changes between a cache's test of its structure and the access.

const tier = $vm.useJIT() ? globalThis.requiredTier ?? 1 : 0;
let serial = 0;
const fill = count => Array.from({ length: count }, (_, i) => `o.filler${i} = 0;`).join(" ");

// One thread makes objects and changes each once, while another uses the latest. `others` is the number of structures that the
// second has seen before: none for the access in line, one for a handler, and many for the megamorphic cache.
function race({ make, change, use, check = "", others }) {
    const [owner, user] = new Function("assert", "currentTier", `
        let current, isReady, isDone; // ${++serial}
        function make() { const o = { __proto__: Object.prototype }; ${make}; return o; }
        function use(o, k) { ${use}; return currentTier(); }
        noInline(use);
        noDFG(make);
        if (${tier} < 3)
            (${tier} < 2 ? noDFG : noFTL)(use);
        return [() => {
            while (!isReady) { }
            const end = preciseTime() + 0.002;
            try {
                do {
                    const batch = [];
                    for (let i = 0; i < 200; ++i) {
                        const o = current = make();
                        for (let wait = i % 100; wait--;) { }
                        ${change};
                        batch.push(o);
                    }
                    for (const o of batch) { ${check}; }
                } while (preciseTime() < end);
            } finally {
                isDone = true;
            }
        }, () => {
            const kept = [];
            let inTier = 0;
            for (let i = 0; i - inTier < 10 * testLoopCount && inTier < 600; ++i)
                inTier += use(kept[i] = ${others} ? { ["other" + i % ${others}]: 0, x: 1 } : make(), "x") >= ${tier};
            current = make();
            isReady = true;
            while (!isDone)
                use(current, "x");
            assert(inTier === 600, "not compiled");
        }];`)((condition, message) => condition || assert(false, `${message}: ${use} beside ${change}, ${others} others`), $vm.currentTier);
    // The DFG would remove the loop that waits.
    noDFG(owner);
    inParallel(2, index => (index ? user : owner)());
}

for (const others of [0, 1, 20]) {
    for (const place of ["o.x", "o[k]"]) {
        for (const fillers of [0, 30]) {
            const make = `${fill(fillers)} o.x = 1`;
            // y gets the slot of x.
            race({ others, make, change: "delete o.x; o.y = 2", use: `const x = ${place}; if (x !== 1 && x !== undefined) assert(false, "read another property")` });
            race({ others, make, change: "delete o.x; o.y = 2", use: `${place} = 1`, check: `assert(o.y === 2, "wrote another property")` });
            race({ others, make: fill(fillers), change: "o.y = 2", use: `${place} = 1`, check: `assert(o.y === 2 && o.x !== 2, "lost a property")` });
        }
    }
}

// This custom setter defines the property on its receiver, and relies on the lock.
for (const others of [0, 20]) {
    race({
        others, make: "Object.setPrototypeOf(o, Iterator.prototype)", change: `Object.defineProperty(o, "constructor", { value: 1, writable: false, configurable: true })`,
        use: "o.constructor = 2", check: `assert(o.constructor === 1, "stored to a read-only property")`,
    });
}

// This one overwrites a field, so no change of structure tells that it needs the lock.
// A new dictionary is rarely cached in time, so those rounds mostly check the generic store.
globalThis.withSetter = $vm.createStaticCustomAccessor();
for (const convert of ["", "$vm.toCacheableDictionary(o)"]) {
    for (let round = 0; round < 5; ++round) {
        race({
            others: 0, make: `Object.setPrototypeOf(o, withSetter); o.testField = 0; ${convert}`, change: `Object.defineProperty(o, "testStaticAccessor", { value: 1 }); Object.defineProperty(o, "testField", { value: 1, writable: false })`,
            use: "o.testStaticAccessor = 2", check: `assert(o.testField === 1, "called a hidden setter")`,
        });
    }
}
