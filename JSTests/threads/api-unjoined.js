//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

function failedThread(thrown) {
    const hasFailed = new Latch;
    const thread = new Thread(() => {
        Promise.resolve().then(() => hasFailed.open());
        throw thrown;
    });
    hasFailed.wait();
    return thread;
}

// A thread that is joined before its starter's next task is not reported.
const joinInTime = () => shouldThrow(() => failedThread(new RangeError).join(), RangeError);
joinInTime();
new Thread(joinInTime).join();

// Any other is, while threads still run. The shell converts the exception to a string before it exits with a failure.
asyncTestStart(1);
new Thread(() => new Latch().wait());
new Thread(() => {
    failedThread({
        toString() {
            shouldBe(Thread.current.id, 0);
            quit();
        }
    });
    fullGC();
});
