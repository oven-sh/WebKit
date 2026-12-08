//@ requireOptions("--useDollarVM=1")
// A job that passes a settlement on without calling a handler does so in the async context it was scheduled in.
// The shell records the async context of each rejection in `asyncContextsWhenRejected`.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(`${message}: expected ${expected} but got ${actual}`);
}

globalThis.asyncContextsWhenRejected = new Map();

function inContext(context, fn) {
    const previous = $vm.asyncContext();
    $vm.setAsyncContext(context);
    try {
        return fn();
    } finally {
        $vm.setAsyncContext(previous);
    }
}

const noop = () => { };
const scheduled = ["scheduled"];
const settled = ["settled"];
const drained = ["drained"];
class Subclass extends Promise { }

const passOn = {
    "then(f)": p => p.then(value => value),
    "then()": p => p.then(),
    "catch(f)": p => p.catch(reason => Promise.reject(reason)),
    "then(f).then(f).then(f)": p => p.then(value => value).then(value => value).then(value => value),
    "resolve(p)": p => new Promise(resolve => resolve(p)),
    "resolve(p), then p gets a constructor": p => new Promise(resolve => {
        resolve(p);
        p.constructor = Promise;
    }),
    "return p": async p => p,
    "return p after an await": async p => {
        await null;
        return p;
    },
    "return p from a handler": p => Promise.resolve().then(() => p),
};
const keep = {
    "finally(() => p)": p => Promise.resolve().finally(() => p),
    "finally(() => promise)": p => p.finally(() => Promise.resolve()),
    "finally(() => thenable)": p => p.finally(() => ({ then(resolve) { resolve(); } })),
    "all": p => Promise.all([1, new Promise(noop), p]),
    "race": p => Promise.race([new Promise(noop), p]),
    "any": p => Promise.any([Promise.reject(), p]),
};

function run(constructor, form, context, when, hasReaction, settle) {
    const source = constructor.withResolvers();
    if (hasReaction)
        source.promise.catch(noop);
    if (when === "before")
        inContext(settled, () => settle(source));
    const derived = inContext(context, () => form(source.promise));
    if (when === "after the jobs")
        inContext(drained, drainMicrotasks);
    if (when !== "before")
        inContext(settled, () => settle(source));
    inContext(drained, () => {
        drainMicrotasks();
        shouldBe($vm.asyncContext(), drained, "put back");
    });
    return derived;
}

function forEachCase(forms, check) {
    for (const [name, form] of Object.entries(forms)) {
        for (const constructor of [Promise, Subclass]) {
            for (const context of [scheduled, undefined]) {
                for (const when of ["before", "after", "after the jobs"]) {
                    for (const hasReaction of [false, true])
                        check(`${name}, ${constructor.name}, ${when}, ${hasReaction}`, context, (wrap, settle) => run(constructor, wrap(form), context, when, hasReaction, settle), hasReaction);
                }
            }
        }
    }
}

for (let round = 0; round < Math.max(1, testLoopCount / 1000); round++) {
    forEachCase({ ...passOn, ...keep }, (name, context, run) => {
        asyncContextsWhenRejected.clear();
        let derived = run(form => form, source => source.reject(1));
        shouldBe(asyncContextsWhenRejected.has(derived), true, name);
        shouldBe(asyncContextsWhenRejected.get(derived), context, name);

        let calls = 0;
        run(form => p => {
            derived = form(p);
            inContext(undefined, () => derived.catch(() => calls++));
            derived.catch(() => calls++);
        }, source => source.reject(1));
        shouldBe(calls, 2, name);
        shouldBe(asyncContextsWhenRejected.has(derived), false, name);
    });

    forEachCase({ ...passOn, race: keep.race, any: keep.any }, (name, context, run, hasReaction) => {
        if (hasReaction)
            return;
        let lastReadIn = "never";
        run(form => form, source => source.resolve({ get then() { lastReadIn = $vm.asyncContext(); } }));
        shouldBe(lastReadIn, context, name);
    });
}

// What script rejects is rejected where the script runs.
for (const combinator of ["all", "race", "any"]) {
    let reject;
    const element = new Promise(noop);
    element.then = (_, onRejected) => { reject = onRejected; };
    const result = inContext(scheduled, () => Promise[combinator]([element]));
    inContext(settled, () => reject(1));
    shouldBe(asyncContextsWhenRejected.get(result), settled, combinator);
}
