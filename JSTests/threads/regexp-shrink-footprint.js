//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// The main thread drops the code of its RegExps while the others make their copies and match.
const state = { regExp: /(a+)b/, done: false };
const threads = Array.from({ length: 3 }, () => new Thread(() => {
    while (!state.done)
        shouldBe(state.regExp.exec("-aab")[1], "aa");
}));

(function turn(round) {
    if (round === 20) {
        state.done = true;
        threads.forEach(thread => thread.join());
        return;
    }
    shouldBe(state.regExp.exec("ab")[1], "a");
    state.regExp = new RegExp(`(a+)b|${round}`);
    shouldBe(state.regExp.exec("ab")[1], "a");
    $vm.shrinkFootprintWhenIdle(true, !!(round & 1));
    setTimeout(() => turn(round + 1), 0);
})(0);
