//@ requireOptions("--useDollarVM=1")
// The embedder async-context slot ($vm.asyncContext) must be captured when a
// promise reaction / async continuation is scheduled and be the current value
// while it runs; a job that captured nothing runs with nothing, and whatever a
// job installs does not leak into the next one.

function shouldBe(actual, expected, msg) {
    if (actual !== expected)
        throw new Error((msg || "") + " expected " + String(expected) + " but got " + String(actual));
}

const get = () => $vm.asyncContext();
const set = v => $vm.setAsyncContext(v);
function inContext(ctx, fn) {
    const prev = get();
    set(ctx);
    try {
        return fn();
    } finally {
        set(prev);
    }
}

const A = ["A"];
const B = ["B"];
let log = [];

// .then on a pending promise, one and two handlers; .then on settled promises.
{
    let resolve;
    const pending = new Promise(r => { resolve = r; });
    const settled = Promise.resolve(1);
    const rejected = Promise.reject(1);
    inContext(A, () => {
        pending.then(() => log.push(["pending.then", get()]));
        pending.then(() => log.push(["pending.then#2", get()]), () => {});
        settled.then(() => log.push(["settled.then", get()]));
        rejected.then(() => {}, () => log.push(["rejected.then", get()]));
        rejected.catch(() => log.push(["rejected.catch", get()]));
        settled.finally(() => log.push(["settled.finally", get()]));
    });
    pending.then(() => log.push(["pending.then (no ctx)", get()]));
    inContext(B, () => {
        pending.then(() => { log.push(["pending.then B", get()]); set(A); /* residue */ });
        pending.then(() => log.push(["pending.then B#2", get()]));
    });
    resolve(1);
    drainMicrotasks();
    shouldBe(get(), undefined, "residue after drain");
    const expected = {
        "pending.then": A, "pending.then#2": A, "settled.then": A, "rejected.then": A, "rejected.catch": A, "settled.finally": A,
        "pending.then (no ctx)": undefined, "pending.then B": B, "pending.then B#2": B,
    };
    for (const [name, ctx] of log)
        shouldBe(ctx, expected[name], name);
    shouldBe(log.length, Object.keys(expected).length, "all handlers ran");
}

// await: pending native promise, settled promise, non-promise, thenable, and a
// promise that already has reactions (spilled inline reaction).
{
    log = [];
    let resolveP;
    const p = new Promise(r => { resolveP = r; });
    async function f(name, value) {
        log.push([name + " before", get()]);
        await value;
        log.push([name + " after", get()]);
        await null;
        log.push([name + " after2", get()]);
    }
    const thenable = { then(r) { log.push(["thenable.then", get()]); r(1); } };
    inContext(A, () => {
        f("pendingA", p);
        f("settledA", Promise.resolve(1));
        f("valueA", 42);
        f("thenableA", thenable);
    });
    inContext(B, () => {
        f("pendingB", p); // second reaction on p: p's inline reaction spills to the list
        f("pendingB2", p);
    });
    f("pendingNone", p);
    // enterWith-style residue inside an async function persists across its own awaits only
    (async () => {
        set(B);
        log.push(["self before", get()]);
        await p;
        log.push(["self after", get()]);
        await 0;
        log.push(["self after2", get()]);
    })();
    set(undefined);
    resolveP(1);
    drainMicrotasks();
    shouldBe(get(), undefined, "residue after drain 2");
    const want = name => {
        const who = name.split(" ")[0];
        if (who === "pendingNone")
            return undefined;
        if (who === "self" || who === "pendingB" || who === "pendingB2")
            return B;
        return A; // pendingA settledA valueA thenableA thenable.then
    };
    for (const [name, ctx] of log)
        shouldBe(ctx, want(name), name);
    shouldBe(log.filter(([n]) => n.endsWith("after2")).length, 8, "all continuations ran");
}

// async generators and for-await
{
    log = [];
    async function* gen(name) {
        log.push([name + " gen start", get()]);
        yield 1;
        log.push([name + " gen after yield", get()]);
        await null;
        yield 2;
        log.push([name + " gen end", get()]);
    }
    async function consume(name) {
        for await (const v of gen(name))
            log.push([name + " body", get()]);
        log.push([name + " done", get()]);
    }
    inContext(A, () => consume("A"));
    consume("none");
    drainMicrotasks();
    let sawA = 0, sawNone = 0;
    for (const [name, ctx] of log) {
        if (name.startsWith("A ")) { shouldBe(ctx, A, name); sawA++; }
        if (name.startsWith("none ")) { shouldBe(ctx, undefined, name); sawNone++; }
    }
    shouldBe(sawA, 6);
    shouldBe(sawNone, 6);
    shouldBe(get(), undefined, "residue after drain 3");
}

// Promise combinators keep the context of the awaiter.
{
    log = [];
    let r1, r2;
    const p1 = new Promise(r => { r1 = r; }), p2 = new Promise(r => { r2 = r; });
    inContext(A, () => {
        (async () => { await Promise.all([p1, p2]); log.push(["all", get()]); })();
        (async () => { await Promise.race([p1, p2]); log.push(["race", get()]); })();
        (async () => { await Promise.allSettled([p1, p2]); log.push(["allSettled", get()]); })();
        (async () => { await Promise.any([p1, p2]); log.push(["any", get()]); })();
    });
    inContext(B, () => r1(1));
    r2(2);
    drainMicrotasks();
    shouldBe(log.length, 4);
    for (const [name, ctx] of log)
        shouldBe(ctx, A, name);
}

// A handler that throws still restores the slot.
{
    inContext(A, () => {
        Promise.resolve().then(() => { set(B); throw new Error("x"); }).catch(() => {});
    });
    drainMicrotasks();
    shouldBe(get(), undefined, "restored after throwing handler");
}

// A job that captured no context and installs one itself does not leak it past its end.
{
    set(undefined);
    Promise.resolve().then(() => { set(A); });
    let seen = "unset";
    Promise.resolve().then(() => { seen = get(); });
    drainMicrotasks();
    shouldBe(seen, undefined, "residue from a sibling microtask");
    shouldBe(get(), undefined, "residue after a microtask that captured nothing");
}

// The module loader loads, links and evaluates an import() in jobs of its own. Where a context was current at the
// import(), they run under it, and what a module puts in the slot ends with the job that ran the module.
{
    log = [];
    const entered = ["entered"];
    globalThis.entered = entered;
    const settled = [];
    const settle = name => [() => settled.push([name, get()]), error => settled.push([name, get(), error])];
    const resources = "./resources/bun-async-context-propagation/";
    inContext(A, () => {
        import(resources + "graph.js").then(...settle("graph"));
        import(resources + "tla-importer.js").then(...settle("tla importer"));
        import(resources + "thenable.js").then(...settle("thenable"));
        import(resources + "enters.js").then(...settle("enters"));
    });
    inContext(B, () => {
        import(resources + "other-graph.js").then(...settle("other graph"));
    });
    import(resources + "plain.js").then(...settle("plain"));
    drainMicrotasks();
    shouldBe(get(), undefined, "residue after the jobs of the module loader");
    const expected = {
        // Module bodies, a static dependency first, and an import() that a body starts.
        "graph dependency": A, "graph": A, "graph nested": A,
        "other graph dependency": B, "other graph": B,
        // A body behind its own await, and the module that waits for it.
        "tla before await": A, "tla after await": A, "tla importer": A,
        // The `then` of a module namespace.
        "namespace then": A,
        // A module that enters a context keeps it to the end of its job, and no longer.
        "enters dependency": A, "enters": entered,
        // An import() under no context.
        "plain dependency": undefined, "plain": undefined,
    };
    for (const [name, ctx] of log)
        shouldBe(ctx, expected[name], name);
    shouldBe(log.length, Object.keys(expected).length, "all module bodies ran");
    const expectedSettled = { "graph": A, "tla importer": A, "thenable": A, "enters": A, "other graph": B, "plain": undefined };
    for (const [name, ctx, error] of settled) {
        shouldBe(error, undefined, "import() of " + name + " rejected with " + error + ":");
        shouldBe(ctx, expectedSettled[name], "import() of " + name);
    }
    shouldBe(settled.length, Object.keys(expectedSettled).length, "all imports settled");
}

// A module that waits for a dependency with a top-level await runs when the body of the dependency ends, in the job of
// whoever began to evaluate the dependency. So a module that B imports runs under A where A's import() began the
// dependency, as in Node.js. Each import() settles under its own context.
{
    log = [];
    let open;
    globalThis.gate = new Promise(resolve => { open = resolve; });
    const settled = [];
    const settle = name => [() => settled.push([name, get()]), error => settled.push([name, get(), error])];
    const resources = "./resources/bun-async-context-propagation/";
    inContext(A, () => {
        import(resources + "waits-first.js").then(...settle("waits first"));
    });
    drainMicrotasks();
    inContext(B, () => {
        import(resources + "waits-second.js").then(...settle("waits second"));
    });
    drainMicrotasks();
    shouldBe(log.length, 1, "the dependency waits");
    open();
    drainMicrotasks();
    shouldBe(get(), undefined, "residue after the modules that waited");
    const expected = { "waits before its await": A, "waits behind its await": A, "waits first": A, "waits second": A };
    for (const [name, ctx] of log)
        shouldBe(ctx, expected[name], name);
    shouldBe(log.length, Object.keys(expected).length, "all modules that waited ran");
    const expectedSettled = { "waits first": A, "waits second": B };
    for (const [name, ctx, error] of settled) {
        shouldBe(error, undefined, "import() of " + name + " rejected with " + error + ":");
        shouldBe(ctx, expectedSettled[name], "import() of " + name);
    }
    shouldBe(settled.length, Object.keys(expectedSettled).length, "both imports settled");
}

// The job that runs the modules behind a top-level await gets the context of the load, not what the slot holds where
// the load begins to evaluate. Here an import() under no context is loaded by a drain that something calls under A:
// the awaiting module runs under A as far as its await, and behind it. The module that waits for it runs later, under
// no context.
{
    log = [];
    let open;
    globalThis.laterGate = new Promise(resolve => { open = resolve; });
    let settledContext = "not settled";
    const resources = "./resources/bun-async-context-propagation/";
    import(resources + "later-importer.js").then(() => { settledContext = get(); });
    inContext(A, () => drainMicrotasks());
    shouldBe(log.length, 1, "the dependency waits");
    open();
    drainMicrotasks();
    shouldBe(get(), undefined, "residue after the module that waited");
    const expected = { "later before its await": A, "later behind its await": A, "later importer": undefined };
    for (const [name, ctx] of log)
        shouldBe(ctx, expected[name], name);
    shouldBe(log.length, Object.keys(expected).length, "the module that waited ran");
    shouldBe(settledContext, undefined, "import() of later importer");
}

// Where the job of a load entered the context of the load, the job behind an await gets what is current where the
// awaiting module begins, as any continuation does. Here that is what a module before it has put in the slot.
{
    log = [];
    let open;
    globalThis.enteredGate = new Promise(resolve => { open = resolve; });
    const resources = "./resources/bun-async-context-propagation/";
    inContext(A, () => {
        import(resources + "sets-then-awaits.js");
    });
    drainMicrotasks();
    shouldBe(log.length, 0, "the module waits");
    open();
    drainMicrotasks();
    shouldBe(get(), undefined, "residue after the module that waited");
    shouldBe(log.length, 1, "the module that waited ran");
    shouldBe(log[0][1], globalThis.entered, "behind sets and awaits");
}
