//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");
load("./resources/inline-caches.js", "caller relative");

// What globalThis lacks or inherits. A global object is flattened only once, so each change gets a new one.
new Thread(() => {
    const changes = [
        (o, name) => o[name] = 1,
        (o, name) => o.loadString(`var ${name} = 1`),
        (o, name) => o.loadString(`function ${name}() { }; ${name} = 1`),
        (o, name) => o.eval(`var ${name} = 1`),
        (o, name) => o.Object.prototype[name] = 1,
    ];
    for (const [expression, key, before] of [["typeof o.window", "window", "undefined"], ["typeof o[k]", "window", "undefined"], ["typeof o.valueOf", "valueOf", "function"]]) {
        for (const change of changes) {
            const global = createGlobalObject().globalThis;
            // Reading a lazy property changes the structure too.
            [global.loadString, global.eval, global.Object];
            check(expression, { base: () => global, key, before, change: o => change(o, key), after: "number" });
        }
    }

    // Neither an inherited getter nor a way through a poly proto object has a case.
    const makePolyProto = () => class { };
    for (let i = 0; i < 200; ++i)
        new (makePolyProto())().own = 1;
    for (const [prototype, before] of [[{ get x() { return this === this.globalThis; } }, true], [new (makePolyProto()), undefined]]) {
        const global = $vm.createGlobalObject(prototype).globalThis;
        check("o.x", { base: () => global, before, change: () => define(prototype, "x", { value: 2 }), after: 2, isCached: false });
    }
}).join();
