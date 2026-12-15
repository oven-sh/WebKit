//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// A thread that looks at an array while another restricts it sees it as it was before or after that.
let array = [1], isDone = false;
const readers = Array.from({ length: 3 }, () => new Thread(() => {
    let refusals = 0;
    while (!isDone) {
        try {
            shouldBe(Array.prototype.indexOf.call(array, 5), -1);
        } catch (error) {
            if (!(error instanceof ConcurrentAccessError))
                throw error;
            ++refusals;
        }
    }
    return refusals;
}));
for (let i = 0; i < 400_000; i++)
    Thread.restrict(array = [1, 2]);
isDone = true;
for (const reader of readers)
    shouldBe(reader.join() >= 0, true);
