//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10", "--thresholdForFTLOptimizeAfterWarmUp=20", "--thresholdForFTLOptimizeSoon=20")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=20", "--thresholdForOptimizeAfterLongWarmUp=20", "--thresholdForOptimizeSoon=20")
load("./resources/meetings.js", "caller relative");

// An early pass leaves a retest of two structures. A later one proves one of them and folds `x`, which only that one watches.
var outer, changeConstant;
atEachNode("a property that is folded for fewer structures than were tested", {
    prepare(place) {
        [outer, changeConstant] = new Function(`
            const fresh = () => ({ k${place}: 0, x: 1, a: 0 }), constant = fresh(), small = fresh(), large = fresh(), flag = new Int32Array(1);
            large.b = 0;
            constant.a = 1;
            constant.a = 0;
            function read(o, isLarge) { let t; if (isLarge) t = o.b; else t = o.a; const isUp = flag[0]; return t + isUp * 10 + o.x; }
            function outer() { const c = { v: false }; return read(constant, c.v); }
            noInline(outer);
            for (let i = 0; i < 60; ++i)
                read(i & 1 ? large : small, !!(i & 1));
            large.x = 3;
            for (let i = 0; i < 1000; ++i)
                outer();
            return [outer, () => { constant.b = 0; constant.x = 2; flag[0] = 1; }];`)();
    },
    make: () => [],
    use() { return outer(); },
    change() { changeConstant(); },
    check: result => result !== 11,
});
