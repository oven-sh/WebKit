//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDFGJIT=0", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

assert(jscOptions().useJSThreadsJIT);

// The arguments of apply() are elements that the array had, also while another thread converts it or makes it shorter.
const llintTrue = $vm.llintTrue;
const list = () => Array.of(1, 1, 1, 1, 1, 1, 1, 1);
const shared = { list: list() };

function check(a, b, c, d, e, f, g, h) {
    shouldBe(b, 1);
    assert(a === 1 || a === 0.5);
    assert(typeof h === "undefined" || h === 1);
}

function apply() {
    check.apply(null, shared.list);
    check(...shared.list);
    return llintTrue();
}

const changes = [
    () => { shared.list[0] = 0.5; shared.list = list(); },
    () => { shared.list.pop(); shared.list.push(1); },
];

for (const change of changes) {
    const callers = { left: 3 };
    inParallel(4, index => {
        if (!index) {
            while (Atomics.load(callers, "left"))
                change();
            return;
        }
        try {
            for (const end = Date.now() + 60000; apply() && $vm.useJIT();)
                assert(Date.now() < end, "apply() has not been compiled");
            for (let i = 0; i < 20 * testLoopCount; ++i)
                apply();
        } finally {
            Atomics.sub(callers, "left", 1);
        }
    });
}
