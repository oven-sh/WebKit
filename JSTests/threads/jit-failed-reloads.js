//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
//@ requireOptions("--osrExitCountForReoptimization=0", "--osrExitCountForReoptimizationFromLoop=0")
load("./resources/meetings.js", "caller relative");

// Here each exit costs a compilation. One has to be enough to learn that reloads fail, wherever they do.
function test(body, makeObject, change)
{
    let before, func;
    atEachNode(body, {
        make(isForMeeting) {
            if (isForMeeting && func)
                before ??= reoptimizationRetryCount(func);
            return [makeObject(), { use: null }];
        },
        use: `use(o, out) { out.use = use; return ${body}; }`,
        change,
        check: (result, _, out) => { func = out.use; return result > 0; },
    });
    if (requiredTier === 3)
        shouldBe(`${body}: ${reoptimizationRetryCount(func) - before}`, `${body}: 1`);
}

const ones = () => new Float64Array(2).fill(1.5);
const readA = o => o.a, readB = o => o.b, readC = o => o.c;
for (const reads of [["o.a", "o.b", "o.c"], ["readA(o)", "readB(o)", "readC(o)"]])
    test(reads.map(read => `${read}[0] + ${read}[1]`).join(" + "), () => ({ a: ones(), b: ones(), c: ones() }), o => { o.a = o.b = o.c = ones(); });

test("o.items[0] + o.items[1] + o.items[2] + o.items[3] + o.items[4]", () => ({ items: Array.of(1, 1, 1, 1, 1) }), ({ items }) => { items.push(...new Array(50).fill(1)); });

// Each read converts these arrays, so their butterflies are only merged once the repeated conversions are gone.
let made = 0;
function integersOrDoubles()
{
    const items = JSON.parse("[1, 1, 1, 1, 1]");
    if (made++ & 1)
        items.push(0.5);
    return { items };
}
test("o.items[4] + o.items[3] + o.items[2] + o.items[1] + o.items[0]", integersOrDoubles, ({ items }) => { items.push(...new Array(50).fill(1)); });
