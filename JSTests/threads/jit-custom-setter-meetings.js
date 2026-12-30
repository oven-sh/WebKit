//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/meetings.js", "caller relative");

// Optimized code calls a native setter itself. This one stores its receiver in the value. Behind a flag that announces a change, it must not be called.
var holder, middle;
const hide = object => { Object.defineProperty(object, "customAccessor", { value: 1, writable: true, configurable: true }); };
for (const change of [hide, () => hide(middle), () => hide(holder), () => delete holder.customAccessor, o => Object.setPrototypeOf(o, null)]) {
    atEachNode(`a native setter and ${change}`, {
        prepare(place) {
            holder = Object.assign($vm.createCustomTestGetterSetter(), { ["unique" + change + place]: 0 });
            middle = Object.create(holder);
        },
        make: () => [Object.assign(Object.create(middle), { own: 1 }), { isUp: false }, { result: null }],
        use(o, flag, value) { const own = o.own, isUp = flag.isUp; o.customAccessor = value; return own && isUp; },
        change(o, flag) { change(o); flag.isUp = true; },
        check: (isUp, o, _, value) => value.result === o ? isUp === false : typeof isUp === "boolean" && Object.hasOwn(o, "customAccessor"),
    });
}
