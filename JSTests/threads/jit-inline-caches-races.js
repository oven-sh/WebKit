//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useDFGJIT=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");

// The object changes between a cache's test of its structure and the access.

let serial = 0;
const fill = count => Array.from({ length: count }, (_, i) => `o.filler${i} = 0;`).join(" ");

// One thread makes objects and changes each once, while another uses the latest. `others` is the number of structures that the
// second has seen before: none for the access in line, one for a handler, and many for the megamorphic cache.
function race({ make, change, use, check = "", others }) {
    const [owner, user] = new Function("assert", "isInterpreted", `
        let current, isReady, isDone; // ${++serial}
        function make() { const o = { __proto__: Object.prototype }; ${make}; return o; }
        function use(o, k) { ${use}; }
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
            for (let i = 0; i < 600; ++i)
                use(kept[i] = ${others} ? { ["other" + i % ${others}]: 0, x: 1 } : make(), "x");
            current = make();
            isReady = true;
            while (!isDone)
                use(current, "x");
            assert(!isInterpreted() || !$vm.useJIT(), "not compiled");
        }];`)((condition, message) => condition || assert(false, `${message}: ${use} beside ${change}, ${others} others`), $vm.llintTrue);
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
