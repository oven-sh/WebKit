//@ defaultNoEagerRun

// What makes code takes a lock. What runs before that is not to lose its samples to it.
if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    const [inARow, beforeLock] = ["inARow", "beforeLock"].map(name => new Function(`return function ${name}(count) {
        let sum = 0;
        for (let i = 0; i < count; i++)
            sum = (sum * 31 + i) | 0;
        return sum;
    }`)());
    noInline(inARow);
    noInline(beforeLock);
    for (let i = 0; i < testLoopCount; i++) {
        inARow(100);
        beforeLock(100);
    }

    let patterns = 0;
    const lockTakers = [
        function makeCodeBlock() { return (0, eval)("this"); },
        function makeMachineCode() { return new RegExp("a" + patterns++).test("b"); },
    ];

    startSamplingProfiler({ intervalInMicroseconds: stretchInSlowBuild(100), recordsSamplesWithoutFrames: true });
    for (const takeLock of lockTakers) {
        noInline(takeLock);
        let count = 100;
        const step = sampleOnly(() => {
            for (let start = preciseTime(), end = start + stretchInSlowBuild(0.005); start < end;) {
                for (let i = 0; i < 200; i++)
                    inARow(count);
                const middle = preciseTime();
                for (let i = 0; i < 200; i++) {
                    beforeLock(count);
                    takeLock();
                }
                const now = preciseTime();
                // Both are to be short, as what is lost is the time it takes to suspend a thread.
                count = middle - start < (now - middle) / 4 ? count * 2 : Math.max(count / 2, 50);
                start = now;
            }
        });

        // A thread that is kept from running collects samples wherever it happens to be, so one batch proves nothing wrong.
        for (let tally, batches = 0; !(tally?.withTopFrame("beforeLock") > tally?.withTopFrame("inARow") / 2);) {
            assert(batches++ < 10, `${takeLock.name}: ${tally}`);
            tally = new Tally().repeatUntil(tally => tally.withTopFrame("inARow") >= 80, step);
        }
    }
}
