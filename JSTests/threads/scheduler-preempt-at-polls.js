//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadTimeSlice=100000", "--jsThreadsPreemptAtPolls=100000")
load("./resources/harness.js", "caller relative");

// With time slices alone, this would take 1000 seconds.
const state = { turn: 0 };
inParallel(2, thread => {
    for (let turn = thread; turn < 10000; turn += 2) {
        while (state.turn !== turn);
        state.turn = turn + 1;
    }
});
shouldBe(state.turn, 10000);
