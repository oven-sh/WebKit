//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDFGJIT=0", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// The engine turns it off if it cannot find its thread-local word.
assert(jscOptions().useJSThreadsJIT);

// Code that one VM has compiled has to use the exception, the stack limit and the callees of the VM that runs it.
const source = `
    function inInterpreter() { return llintTrue(); }
    function thrower(value) { throw value; }
    function recurse(depth) { return recurse(depth + 1) + 1; }
    function sum(a, b, c) { return a + b + (c === undefined ? 0 : c); }
    function callIt(f, value) { return f(value); }
    function notEval(eval, value) { return eval(value); }
    function countDown(n) { "use strict"; return n ? countDown(n - 1) : 0; }
    function check(actual, expected) { if (!is(actual, expected)) fail(actual, expected); }
    const bound = sum.bind(null, 1);
    const pick = new Function("return " + Array.from({ length: 20 }, (_, i) => "(other => n => n === " + i + " ? x => x + " + i + " : other(n))(").join("") + ")".repeat(20))();

    return id => {
        while (hasJIT && inInterpreter()) { }
        for (let i = 0; i < ${testLoopCount}; i++) {
            let caught;
            try { thrower(id + i); } catch (value) { caught = value; }
            check(caught, id + i);
            check(sum(id, i), id + i);
            check(bound(id, i), id + i + 1);
            check(callIt(pick(i % 20), id), id + i % 20);
            check(notEval(abs, -id), id);
            check(floor(id + 0.5), id);
            check(abs("-" + id), id);
            check(countDown(3), 0);
            // Without threads these types would have the addition patched.
            if (i > ${testLoopCount / 2}) {
                check(sum(id, 0.5), id + 0.5);
                check(sum("", id, ""), "" + id);
            }
            if (i % 1000)
                continue;
            let errors = 0;
            try { recurse(0); } catch { errors++; }
            try { callIt(abs, 1n); } catch { errors++; }
            try { callIt(id, 0); } catch { errors++; }
            check(errors, 3);
        }
    };
`;

let version = 0;
function makeWork() {
    return new Function("llintTrue", "hasJIT", "abs", "floor", "is", "fail", source + "// " + version++)($vm.llintTrue, $vm.useJIT(), Math.abs, Math.floor, Object.is, shouldBe);
}

function runOnAll(work) {
    const threads = [];
    for (let id = 1; id <= 8; id++)
        threads.push(new Thread(work, id));
    work(9);
    for (const thread of threads)
        thread.join();
}

const compiledByMain = makeWork();
compiledByMain(1);
runOnAll(compiledByMain);

const compiledByThread = makeWork();
new Thread(compiledByThread, 1).join();
runOnAll(compiledByThread);

runOnAll(makeWork());
