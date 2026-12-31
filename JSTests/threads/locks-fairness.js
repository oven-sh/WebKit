//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// The others hold the lock nearly all of the time, and go on until the first thread has had its turns.
for (const occupy of [array => array.indexOf(-1), array => array.reverse()]) {
    const array = new Array(20000).fill(0);
    const state = { isDone: false };
    inParallel(4, index => {
        if (index) {
            while (!state.isDone)
                occupy(array);
            return;
        }
        for (let i = 1; i <= 10; ++i) {
            shouldBe(array.push(i), 20000 + i);
            assert(array.includes(i));
        }
        state.isDone = true;
    });
}
