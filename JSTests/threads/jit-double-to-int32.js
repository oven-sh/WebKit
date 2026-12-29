//@ requireOptions("--useJSThreads=1", "--validateDoesGC=0", "--fireNoThreadsWatchpointAtStart=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Code from before the first Thread, and from after it.
function test(name)
{
    const fill = new Function("view", "value", `for (let i = 0; i < view.length; ++i) view[i] = value; return currentTier(); // ${name}`);
    noInline(fill);
    const view = new Int32Array(8);
    shouldReachTier(name, () => fill(view, 1.5));
    for (const value of [2.5, 2 ** 64 + 2 ** 12, NaN]) {
        fill(view, value);
        shouldBe(view[7], value | 0);
    }
}
test("main");
new Thread(() => test("thread")).join();
