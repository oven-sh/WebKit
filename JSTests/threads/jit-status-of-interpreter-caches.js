//@ skip unless $jitTests
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useBaselineJIT=0", "--forceCodeBlockLiveness=1")
load("./resources/harness.js", "caller relative");

function statusOf(func, opcode) {
    const line = $vm.profilesFor(func).split("\n").find(line => line.split(" ")[0] === opcode);
    return line.split(" status ")[1];
}

// The DFG is told only of own properties, since it goes on to check the base for the structure that the site has.
for (const [base, name, expected] of [[{ a: 1, b: 2 }, "b", "Simple loads 1"], [Object.create({ a: 1, c: 2 }), "c", "NoInformation"], ["text", "charAt", "NoInformation"]]) {
    const get = new Function("base", `return base.${name}`);
    for (let i = 0; i < 10; ++i)
        get(base);
    shouldBe(statusOf(get, "op_get_by_id"), expected);
}

// The DFG compiles a store of which it has no information as an exit.
{
    function put(base) { base.added = 1; }
    put({ a: 1 });
    fullGC();
    assert(statusOf(put, "op_put_by_id") !== "NoInformation");
}

// A site that sees several structures is refilled at each store, while a compiler thread may be reading it. A Thread stands in for that one.
{
    function put(base) { base.last = 1; }
    function fill() {
        put({ a: 1 });
        put({ a: 1, b: 2, c: 3 });
        put({ last: 0 });
    }
    fill();

    const control = { stop: false };
    const reader = new Thread(() => {
        try {
            const valid = ["Simple adds 1 after 0", "Simple adds 3 after 2", "Simple replaces 0"];
            for (let seen = 0; seen < 100 * testLoopCount;) {
                const status = statusOf(put, "op_put_by_id");
                if (valid.includes(status))
                    ++seen;
                else
                    shouldBe(status, "LikelyTakesSlowPath");
            }
        } finally {
            control.stop = true;
        }
    });
    while (!control.stop)
        fill();
    reader.join();
}
