//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/meetings.js", "caller relative");

// A prototype that cannot be watched is tested instead. It changes first, and then the object gets the structure that selects it.
var middle, heir, Base, storeX;
function prepare(place)
{
    Base = function () { };
    middle = { };
    heir = Object.create(middle); // That gives it a structure of its own.
    $vm.makeStructureUnwatchable(middle);

    // It meets too many structures for the parser, so constant folding makes the store.
    storeX = new Function("o", "value", `o.x = value; // ${place}`);
    const caller = new Function("o", `storeX(o, 1); // ${place}`);
    noInline(caller);
    for (let i = 0; i < 3000; ++i)
        caller({ ["name" + (i < 1500 ? 0 : i & 31)]: 1 });
}
const withX = () => [Object.assign(Object.create(middle), { a: 1, x: 1 })];
const withoutX = () => { const [o] = withX(); delete o.x; return [o]; };

for (const [source, check] of [
    ["return o.x", result => result !== undefined],
    ["return 'x' in o", result => result],
    ["o.x = 2", (_, o) => !Object.hasOwn(o, "x")],
    ["storeX(o, o.a)", (_, o) => !Object.hasOwn(o, "x")],
]) {
    for (const others of [[], [withX]]) {
        atEachNode(`${source} on ${1 + others.length} structures`, {
            prepare,
            make: isForMeeting => isForMeeting ? withX() : withoutX(),
            others,
            use: `use(o) { ${source}; }`,
            change(o) { Object.defineProperty(middle, "x", { get: () => 3, set(_) { } }); delete o.x; },
            check,
        });
    }
}

const moved = () => [Object.setPrototypeOf(Object.create(Base.prototype), middle)];
atEachNode("instanceof", {
    prepare,
    make: isForMeeting => isForMeeting ? [Object.create(Base.prototype)] : moved(),
    use(o) { return o instanceof Base; },
    change(o) { Object.setPrototypeOf(middle, Base.prototype); Object.setPrototypeOf(o, middle); },
    check: result => result,
});
