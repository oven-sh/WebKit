//@ requireOptions("--forceSamplingProfilerToMissStacks=1", "--useSamplingProfiler=1", "--useShadowRealm=1")
//@ defaultNoEagerRun

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    function work() {
        spin(0.2);
        // These enter the VM again, in one way and in the other.
        JSON.stringify({ toJSON: () => spin(0.2) });
        new Float64Array(2).sort(function compare() { spin(0.2); });
    }
    noInline(work);

    class Subclass extends Promise { }
    const realm = new ShadowRealm;
    function wrap(expression, name) {
        const wrapper = realm.evaluate(`var target = callback => { callback(); }; ${expression}`);
        // The wrapper has taken the first one.
        realm.evaluate(`Object.defineProperty(target, "name", { value: "${name}" }), 0`);
        return wrapper;
    }
    const entries = {
        noArguments: resolve => Promise.resolve().finally(function noArguments() { work(); resolve(); }),
        oneArgument: resolve => Promise.resolve(1).then(function oneArgument() { work(); resolve(); }),
        timer: resolve => setTimeout(function timer() { work(); resolve(); }, 0),
        thenable: resolve => Promise.resolve().then(() => ({ then: function thenable() { work(); resolve(); } })),
        asyncFunction: resolve => (async function asyncFunction() { await undefined; work(); resolve(); })(),
        asyncGenerator: resolve => (async function* asyncGenerator() { await undefined; work(); resolve(); })().next(),
        sleepSeconds: resolve => Promise.resolve(0.001).then(sleepSeconds).then(resolve),
        "bound work": resolve => Promise.resolve().then(work.bind()).then(resolve),
        targetOfProxy: resolve => Promise.resolve().then(new Proxy(new Proxy(function targetOfProxy() { work(); resolve(); }, { }), { })),
        apply: resolve => Promise.resolve().then(new Proxy(work, { apply() { work(); resolve(); } })),
        wrapped: resolve => Promise.resolve(() => { work(); resolve(); }).then(wrap("target", "wrapped")),
        wrappedBehindProxy: resolve => Promise.resolve(() => { work(); resolve(); }).then(wrap("new Proxy(target, { })", "wrappedBehindProxy")),
        afterFulfillment: resolve => Subclass.resolve().finally(function afterFulfillment() { work(); resolve(); }),
        afterRejection: resolve => Subclass.reject().finally(function afterRejection() { work(); resolve(); }).catch(() => { }),
        callsProxy: resolve => Promise.resolve().then(function callsProxy() { new Proxy(work, { apply(target) { target(); } })(); resolve(); }),
        callsProxyAgain: resolve => Promise.resolve(new Proxy(work, { })).then(function callsProxyAgain(proxy) { proxy(); proxy(); resolve(); }),
    };

    startSamplingProfiler({ intervalInMicroseconds: 100 });
    let tally = new Tally;
    work();
    tally.update();
    assert(!tally.total, "they have to be asked for: " + tally);

    startSamplingProfiler({ recordsSamplesWithoutFrames: true });
    pauseSamplingProfiler();
    function expectOnly(name) {
        const tally = new Tally().repeatUntil(tally => tally.stackTraces >= 10, sampleOnly(work));
        assert(tally.withStack(name) === tally.stackTraces && !tally.Program, `${name}: ${tally}`);
    }
    expectOnly("(program)");

    runAsyncTest(async () => {
        globalThis.runInModule = () => expectOnly("(module)");
        await import("./sampling-profiler/module.js");

        for (const [name, enter] of Object.entries(entries)) {
            const tally = await new Tally().repeatAsyncUntil(tally => tally.withStack(name) >= 10, () => {
                startSamplingProfiler();
                return new Promise(enter).then(pauseSamplingProfiler);
            });
            const others = Object.keys(entries).filter(other => other !== name).concat("work", "spin", "toJSON", "compare", "(no frames)");
            assert(!others.some(other => tally.withStack(other)), `${name}: ${tally}`);
        }

        let hasReturned = false;
        class SlowAfterwards extends Promise {
            then(...handlers) {
                if (hasReturned)
                    work();
                hasReturned = false;
                return super.then(...handlers);
            }
        }
        for (let tally; !(tally?.withStack("returns") < tally?.stackTraces / 2);) {
            failIfOutOfTime(() => tally);
            tally = await new Tally().repeatAsyncUntil(tally => tally.stackTraces >= 20, () => {
                startSamplingProfiler();
                return SlowAfterwards.resolve().finally(function returns() { hasReturned = true; }).then(pauseSamplingProfiler);
            });
        }
    });
}
