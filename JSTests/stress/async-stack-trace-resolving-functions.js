//@ requireOptions("--useAsyncStackTrace=1")

// A promise that settles through the resolve function of another promise: `p.then(resolve, reject)`.
// The async stack trace goes on with what awaits the promise of that resolve function.

function shouldBe(actual, expected, name) {
    if (actual !== expected)
        throw new Error(`${name}: expected "${expected}" but got "${actual}"`);
}

// leaf() makes its Error after run() and the jobs that run() queued are done, so that every reaction is in place.
let stack;
let release;
async function leaf() {
    await new Promise(resolve => { release = resolve; });
    stack = new Error().stack;
}

function asyncFrames(name, run) {
    stack = undefined;
    run();
    drainMicrotasks();
    release();
    drainMicrotasks();
    if (typeof stack !== "string")
        throw new Error(`${name}: leaf() did not run`);
    return stack.split("\n").filter(line => line.startsWith("async ")).map(line => line.replace(/@.*/, "")).join();
}

function follows(name, wrap, expected = "async inner,async outer") {
    shouldBe(asyncFrames(name, () => {
        async function inner() { await wrap(leaf()); }
        async function outer() { await inner(); }
        outer();
    }), expected, name);
}

function stops(name, wrap) {
    shouldBe(asyncFrames(name, () => {
        async function inner() { await wrap(leaf()); }
        async function outer() { await inner(); }
        outer();
    }), "", name);
}

class Query extends Promise {
    static get [Symbol.species]() { return Promise; }
    constructor(run) {
        super(() => { });
        this.run = run;
    }
    then(onFulfilled, onRejected) { return this.run().then(onFulfilled, onRejected); }
}

class Sub extends Promise { }

class SubWithOtherSpecies extends Promise {
    static get [Symbol.species]() { return function (executor) { executor(() => { }, () => { }); }; }
}

const never = new Promise(() => { });

function links(promise, count) {
    for (let i = 0; i < count; i++) {
        const previous = promise;
        promise = new Promise((resolve, reject) => { previous.then(resolve, reject); });
    }
    return promise;
}

// The resolve function of each kind, as the fulfill handler of the only reaction.
follows("new Promise, then(resolve, reject)", promise => new Promise((resolve, reject) => { promise.then(resolve, reject); }));
follows("new Promise, then(resolve)", promise => new Promise(resolve => { promise.then(resolve); }));
follows("new Promise, then(resolve).catch(reject)", promise => new Promise((resolve, reject) => { promise.then(resolve).catch(reject); }));
follows("new Promise, then(resolve, closure)", promise => new Promise((resolve, reject) => { promise.then(resolve, error => reject(error)); }));
follows("Promise.withResolvers", promise => {
    const { promise: result, resolve, reject } = Promise.withResolvers();
    promise.then(resolve, reject);
    return result;
});
follows("await thenable", promise => ({ then(resolve, reject) { promise.then(resolve, reject); } }));
follows("await thenable, then(resolve)", promise => ({ then(resolve) { promise.then(resolve); } }));
follows("await a Promise subclass with its own then", promise => new Query(() => promise));
follows("resolve(thenable)", promise => new Promise(resolve => { resolve({ then(resolve, reject) { promise.then(resolve, reject); } }); }));
follows("Promise.resolve(thenable)", promise => Promise.resolve({ then(resolve, reject) { promise.then(resolve, reject); } }));
follows("an async function returns a thenable", promise => (async () => ({ then(resolve, reject) { promise.then(resolve, reject); } }))());
follows("two links", promise => new Promise((resolve, reject) => {
    new Promise((resolve, reject) => { promise.then(resolve, reject); }).then(resolve, reject);
}));
follows("an async function between two links", promise => new Promise((resolve, reject) => {
    async function middle() { await { then(resolve, reject) { promise.then(resolve, reject); } }; }
    middle().then(resolve, reject);
}), "async middle,async inner,async outer");

// then() of these promises does not take its fast path, and the reaction is a cell of another class.
follows("a subclass instance, then(resolve)", promise => new Promise(resolve => {
    new Sub((resolve, reject) => { promise.then(resolve, reject); }).then(resolve);
}));
follows("then(resolve) with a species that is no promise", promise => new Promise(resolve => {
    new SubWithOtherSpecies((resolve, reject) => { promise.then(resolve, reject); }).then(resolve);
}));

// The walk follows 32 links between two async functions.
follows("32 links", promise => links(promise, 32));
follows("32 links on each side of an async function", promise => {
    async function middle() { await links(promise, 32); }
    return links(middle(), 32);
}, "async middle,async inner,async outer");

// The link next to the combinators that the walk follows.
for (const combinator of ["all", "allSettled", "any", "race"]) {
    follows(`Promise.${combinator} of a link`, promise => Promise[combinator]([new Promise((resolve, reject) => { promise.then(resolve, reject); })]));
    follows(`a link of Promise.${combinator}`, promise => new Promise((resolve, reject) => { Promise[combinator]([promise]).then(resolve, reject); }));
}

// The code of the Promise constructor is collected and linked again. The resolve function is still known.
fullGC();
follows("new Promise after a collection", promise => new Promise((resolve, reject) => { promise.then(resolve, reject); }));

// What V8 does not follow either.
stops("reject function only", promise => new Promise((resolve, reject) => { promise.then(undefined, reject); }));
stops("catch(reject)", promise => new Promise((resolve, reject) => { promise.catch(reject); }));
stops("then(closure, reject)", promise => new Promise((resolve, reject) => { promise.then(value => resolve(value), reject); }));
stops("closures", promise => new Promise((resolve, reject) => { promise.then(value => resolve(value), error => reject(error)); }));
stops("then(reject)", promise => new Promise((resolve, reject) => { promise.then(reject); }));
stops("catch(resolve)", promise => new Promise(resolve => { promise.catch(resolve); }));
stops("then(undefined, resolve)", promise => new Promise(resolve => { promise.then(undefined, resolve); }));
stops("a subclass instance, then(undefined, resolve)", promise => new Promise(resolve => {
    new Sub((resolve, reject) => { promise.then(resolve, reject); }).then(undefined, resolve);
}));
stops("then() with no handler", promise => new Promise(() => {
    new Promise((resolve, reject) => { promise.then(resolve, reject); }).then();
}));
stops("33 links", promise => links(promise, 33));
stops("two reactions, the resolve function first", promise => new Promise((resolve, reject) => { promise.then(resolve, reject); promise.then(() => { }); }));
stops("two reactions, the resolve function last", promise => new Promise((resolve, reject) => { promise.then(() => { }); promise.then(resolve, reject); }));
stops("the resolve function was called with a promise", promise => new Promise((resolve, reject) => { promise.then(resolve, reject); resolve(never); }));
stops("the promise of the resolve function is settled", promise => new Promise((resolve, reject) => { promise.then(resolve, reject); reject(new Error("rejected")); }).catch(() => never));
stops("withResolvers: the resolve function was called with a promise", promise => {
    const { promise: result, resolve, reject } = Promise.withResolvers();
    promise.then(resolve, reject);
    resolve(never);
    return result;
});
stops("thenable: the resolve function was called with a promise", promise => ({ then(resolve, reject) { promise.then(resolve, reject); resolve(never); } }));
stops("thenable: the reject function was called", promise => Promise.resolve({ then(resolve, reject) { promise.then(resolve, reject); reject(new Error("rejected")); } }).catch(() => never));
stops("resolve(thenable): the resolve function was called with a promise", promise => new Promise(resolve => {
    resolve({ then(resolve, reject) { promise.then(resolve, reject); resolve(never); } });
}));

// Something awaits the promise that then() returned. The walk goes to the promise of the resolve function only.
shouldBe(asyncFrames("then() result awaited, resolve function of an awaited promise", () => {
    const target = Promise.withResolvers();
    async function other() { await target.promise; }
    async function inner() { await leaf().then(target.resolve); }
    other();
    inner();
}), "async other", "then() result awaited, resolve function of an awaited promise");
shouldBe(asyncFrames("then() result awaited, resolve function of a promise with a handler", () => {
    const target = Promise.withResolvers();
    target.promise.then(() => { });
    async function inner() { await leaf().then(target.resolve); }
    inner();
}), "", "then() result awaited, resolve function of a promise with a handler");
shouldBe(asyncFrames("then() result awaited, resolve function of a promise with no reaction", () => {
    const target = Promise.withResolvers();
    async function inner() { await leaf().then(target.resolve); }
    inner();
}), "", "then() result awaited, resolve function of a promise with no reaction");

// Nothing awaits the promise of the resolve function.
shouldBe(asyncFrames("no awaiter", () => {
    new Promise((resolve, reject) => { leaf().then(resolve, reject); });
}), "", "no awaiter");

// Error.stackTraceLimit counts the async frames behind a link.
{
    const limit = Error.stackTraceLimit;
    Error.stackTraceLimit = 2;
    shouldBe(asyncFrames("stackTraceLimit", () => {
        async function a() { await new Promise((resolve, reject) => { leaf().then(resolve, reject); }); }
        async function b() { await new Promise((resolve, reject) => { a().then(resolve, reject); }); }
        async function c() { await new Promise((resolve, reject) => { b().then(resolve, reject); }); }
        c();
    }), "async a,async b", "stackTraceLimit");
    Error.stackTraceLimit = limit;
}

// Cycles of links end, with any limit.
for (const limit of [10, Infinity]) {
    const previous = Error.stackTraceLimit;
    Error.stackTraceLimit = limit;

    shouldBe(asyncFrames("a promise that its own resolve function settles", () => {
        const { promise, resolve } = Promise.withResolvers();
        leaf().then(resolve);
        promise.then(resolve);
    }), "", "self cycle");

    shouldBe(asyncFrames("two promises that settle each other", () => {
        const a = Promise.withResolvers();
        const b = Promise.withResolvers();
        leaf().then(a.resolve);
        a.promise.then(b.resolve);
        b.promise.then(a.resolve);
    }), "", "cycle of two");

    shouldBe(asyncFrames("a cycle through an async function", () => {
        async function a() {
            await 0;
            await new Promise((resolve, reject) => {
                leaf().then(resolve, reject);
                promise.then(resolve, reject);
            });
        }
        const promise = a();
    }), "async a", "cycle through an async function");

    shouldBe(asyncFrames("a cycle through two async functions", () => {
        async function a() {
            await 0;
            await new Promise((resolve, reject) => {
                leaf().then(resolve, reject);
                promise.then(resolve, reject);
            });
        }
        async function b() { await a(); }
        const promise = b();
    }), "async a,async b", "cycle through two async functions");

    Error.stackTraceLimit = previous;
}

// After this write no then() in the realm takes its fast path.
Promise.prototype.constructor = Promise;
follows("new Promise, then(resolve), no fast path", promise => new Promise(resolve => { promise.then(resolve); }));
follows("await thenable, then(resolve), no fast path", promise => ({ then(resolve) { promise.then(resolve); } }));
stops("then(undefined, resolve), no fast path", promise => new Promise(resolve => { promise.then(undefined, resolve); }));
