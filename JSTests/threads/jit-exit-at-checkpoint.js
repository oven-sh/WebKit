//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--ignoreDFGRefusalsForThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--useConcurrentJIT=0")
load("./resources/harness.js", "caller relative");

// An exit from a call that is inlined in the middle of a bytecode leaves state in the VM until that call returns.
// Here the Threads of one VM return in the order in which they have exited, not in the reverse.
const count = 4;
const state = { arrived: 0, turn: -1 };

function waitUntil(key, wanted) {
    for (let value; (value = Atomics.load(state, key)) !== wanted;)
        Atomics.wait(state, key, value);
}

function advance(key) {
    Atomics.add(state, key, 1);
    Atomics.notify(state, key);
}

function waitForTurn(id) {
    advance("arrived");
    waitUntil("turn", id);
    return id;
}
noInline(waitForTurn);

function callee(id) {
    return id < 0 ? id : waitForTurn(id);
}

function caller(...args) {
    return callee(...args) + 1;
}
noInline(caller);

function warmUp(count) {
    while (count--)
        caller(-1);
}

const threads = Array.from({ length: count }, (_, id) => new Thread(() => {
    waitUntil("arrived", id);
    warmUp(testLoopCount);
    const result = caller(id);
    advance("turn");
    return result;
}));
waitUntil("arrived", count);
fullGC();
advance("turn");
threads.forEach((thread, id) => shouldBe(thread.join(), id + 1));
