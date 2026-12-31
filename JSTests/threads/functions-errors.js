//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/lockstep.js", "caller relative");

function makeError() { const error = new Error("message"); return error; }

for (const [error, stacks] of raceOnEach(400, makeError, error => error.stack + error.line)) {
    assert(error.stack.startsWith("makeError@"), error.stack);
    shouldAllBe(stacks, error.stack + error.line);
}

// Materializing for a reader does not undo what another thread did.
const changes = [error => { error.stack = "stored"; }, error => { delete error.line; }, error => error.column, error => Reflect.ownKeys(error)];
for (const [error] of raceOnEach(400, makeError, (error, thread) => changes[thread](error))) {
    shouldBe(error.stack, "stored");
    shouldBe("line" in error, false);
}

raceOnEach(400, makeError, (error, thread) => {
    if (thread & 1)
        Error.captureStackTrace(error);
    else if (thread)
        delete error.stack;
    const { stack } = error;
    assert(stack === undefined || typeof stack === "string");
});

// Threads look up positions in the same code for the first time.
const thrower = round => new Function("n", Array.from({ length: 32 }, (_, n) => `if (n === ${n}) return new Error("${round}");`).join("\n"));
raceOnEach(20, thrower, (f, thread) => {
    for (let i = 0; i < 32; ++i) {
        const n = (i + thread * 8) % 32;
        shouldBe(f(n).line, n + 3);
    }
});

// The stack outlives the thread, and the code that it names.
const errors = Array.from({ length: 10 }, (_, i) => shouldThrow(() => new Thread(() => eval(`(function transient${i}() { null.x; })`)()).join(), TypeError));
fullGC();
fullGC();
errors.forEach((error, i) => assert(error.stack.startsWith(`transient${i}@`), error.stack));

// Code is first linked for a thread when its stack is all but used up.
const linkedLate = Array.from({ length: 4 }, () => eval("(function () { for (const x of [1]) return class { static y = x; }.y; })"));
linkedLate.forEach(f => f());
inParallel(4, thread => shouldBe(function recurse() {
    try {
        return recurse() + 0;
    } catch {
        return linkedLate[thread]();
    }
}(), 1));
