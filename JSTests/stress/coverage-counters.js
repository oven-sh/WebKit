load("./resources/coverage-counters.js", "caller relative");

// The code does what it does wherever the places are.
{
    const source = `(function (o) {
        var local = 1;
        (o.self)().called = (eval)("local");
        (o.a) = typeof (undeclared);
        [(o.b), (o.c) = 2] = [1];
        delete (o.self);
        return o;
    })`;
    const places = [];
    for (let offset = 0; offset < source.length + 2; offset++) places.push(offset, 0, offset, 1 + 2 ** 30);
    const counted = $vm.evaluateWithCoverage(source, new Uint32Array(places), 2);
    shouldBe(
        counted({
            self() {
                return this;
            },
        }),
        { called: 1, a: "undefined", b: 1, c: 2 },
        "everywhere",
    );
}

// A counter that does not fit a narrow or a 16 bit operand.
for (const counter of [127, 128, 255, 256, 32768, 65536]) {
    const counted = $vm.evaluateWithCoverage(`(function () { })`, new Uint32Array([15, counter]), counter + 1);
    counted();
    shouldBe($vm.coverageCounts(counted).indexOf(1), counter, "wide");
}

// The completion value of a program.
for (const marked of [`@1 1; @1 ; @1 `, `@1 1; @1 { @1 }`, `@1 1; @1 @!1 if (false) @0 2;`, `@1 1; @1 do @1 { @1 2; @1 if (true) @1 break; } while (true);`]) {
    const { source, places, expected } = parse(marked);
    shouldBe($vm.evaluateWithCoverage(source, places, expected.length), (0, eval)(source), marked);
}

// An early error.
for (const loop of [`for (@0 eval in {});`, `for (@0 eval of []);`, `for (@0 (@0 eval) in {});`]) {
    const inputs = [loop, `"use strict"; ${loop}`].map(parse).map(({ source, places, expected }) => [source, places, expected.length]);
    shouldBe(call($vm.evaluateWithCoverage, inputs), [undefined, "threw SyntaxError: Cannot modify 'eval' in strict mode."], loop);
}

// A program that could run without code.
{
    let caller;
    Object.defineProperty(globalThis, "jsonp", { set() { caller = new Error().stack.split("\n")[1].split("@")[0]; } });
    $vm.evaluateWithCoverage(`jsonp = {}`, new Uint32Array([0, 0]), 1);
    shouldBe(caller, "global code", "JSONP");
}

// Sources with the same text share code only if they have the same places, and never counts.
{
    const evaluate = (marked) => {
        const { source, places, expected } = parse(marked);
        return $vm.evaluateWithCoverage(source, places, expected.length);
    };
    const run = (f) => {
        for (let i = 0; i < testLoopCount; i++) f(i & 1);
        return f;
    };
    const even = Math.ceil(testLoopCount / 2);
    run(loadString(`(function (a) { return a ? 1 : 2; })`));
    const first = run(evaluate(`(function (a) { return a ? @0 1 : @0 2; })`));
    const second = run(evaluate(`(function (a) { return a ? @0 1 : @0 2; })`));
    const third = run(evaluate(`(function (a) { return a ? 1 : @0 2; })`));
    run(loadString(`(function (a) { return a ? 1 : 2; })`));
    shouldBe($vm.coverageCounts(first), [testLoopCount - even, even], "first");
    shouldBe($vm.coverageCounts(second), [testLoopCount - even, even], "second");
    shouldBe($vm.coverageCounts(third), [even], "third");
}

// Nor do the records of a module.
{
    const key = Symbol();
    const modules = [];
    for (const arms of [`@1 1 : @0 2`, `@1 1 : @0 2`, `1 : @0 2`]) {
        const { source, places, expected } = parse(`@1 export const a = 1; export function f() { @1 return a ? ${arms}; }`);
        $vm.evaluateWithCoverage(source, places, expected.length, key).then(({ f }) => modules.push({ f, expected }));
        drainMicrotasks();
    }
    shouldBe(modules.map(({ f }) => f()), [1, 1, 1], "results");
    for (const { f, expected } of modules) shouldBe($vm.coverageCounts(f), expected, "module");
}

// What has no place takes no more stack to parse.
{
    const deepest = (evaluate) => {
        let depth = 0;
        for (let step = 1 << 16; step; step >>= 1) {
            try {
                evaluate(`${"(".repeat(depth + step)}1${")".repeat(depth + step)}`);
                depth += step;
            } catch { }
        }
        return depth;
    };
    const [plain, counted] = [eval, (source) => $vm.evaluateWithCoverage(source, new Uint32Array(), 0)].map(deepest);
    shouldBe(counted > plain * 0.99, true, `${counted} of ${plain} levels`);
}

// A loop that is entered in one tier and left in another.
{
    const { source, places, expected } = parse(`(function (n) { let sum = 0; for (let i = 0; i < n; i++) @0 { @!0 if (i & 1) @0 do @0 sum++; while (false); } return sum; })`);
    const counted = $vm.evaluateWithCoverage(source, places, expected.length);
    const half = testLoopCount * 5;
    counted(2 * half);
    shouldBe($vm.coverageCounts(counted), [2 * half, half, half, half], "OSR entry");
}

// The places change what a generator saves, and its size is fixed before its body is generated again.
{
    const bodies = [`o["x"] = yield; (1) + (yield); 2;`, `o[@1 "x"] = yield; (@1 1) + (yield); @1 2;`, `o["x"] = yield; (1) + (yield); @1 2;`];
    const all = [...bodies, ...bodies].map((body) => {
        const { source, places, expected } = parse(`(function* (o) { ${body} return o; })`);
        const f = $vm.evaluateWithCoverage(source, places, expected.length);
        return { f, expected, generator: f({}) };
    });
    const { source, places, expected } = parse(`export function f() { } f[@1 "x"] = await pause(); (@1 1) + (await pause()); @1 2;`);
    globalThis.pause = () => new Promise((resolve) => {
        $vm.deleteAllCodeWhenIdle();
        setTimeout(() => {
            fullGC();
            for (const { generator } of all) generator.next(3);
            resolve(3);
        }, 0);
    });
    asyncTestStart(1);
    $vm.evaluateWithCoverage(source, places, expected.length, Symbol()).then(({ f }) => {
        shouldBe([f.x, $vm.coverageCounts(f)], [3, expected], "top-level await");
        for (const { f, expected, generator } of all) shouldBe([generator.next().value, $vm.coverageCounts(f)], [{ x: 3 }, expected], "generator");
        asyncTestPassed();
    });
}
