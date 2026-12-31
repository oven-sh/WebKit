//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Finished code for the root is installed although that sleeps, or waits in its event loop. Until then the compilation keeps alive what the root has let go of.
function compile(state, size)
{
    const func = new Function("x", `for (let i = 0; i < 600; i++); if (x) { ${"x.a = x.b + x(x);".repeat(size)} } return (strings => strings)\`a\``);
    state.target = func();
}
// It collects only once, because an idle Thread tidies up after a collection, which installs the code too.
function isTargetKept(state, compiled)
{
    compiled.wait();
    const reference = new Thread(() => {
        const reference = new WeakRef(state.target);
        state.target = null;
        return reference;
    }).join();
    letCompilersFinish();
    sleepSeconds(0.2);
    fullGC();
    return new Thread(() => !!reference.deref()).join();
}

asyncTest(async () => {
    // The code is ready before there is any Thread.
    const early = { target: null }, compiled = new Latch;
    compile(early, 0);
    letCompilersFinish();
    compiled.open();
    shouldBe(await new Thread(isTargetKept, early, compiled).asyncJoin(), false);

    // So large that the root sleeps before the code is ready.
    const late = { target: null }, compiling = new Latch, over = new Latch;
    const watcher = new Thread(() => {
        try {
            return isTargetKept(late, compiling);
        } finally {
            over.open();
        }
    });
    compile(late, 25000);
    compiling.open();
    over.wait();
    shouldBe(watcher.join(), false);
});
