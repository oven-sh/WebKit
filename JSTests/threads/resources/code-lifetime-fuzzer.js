// Threads share random functions whose code is compiled, invalidated, cancelled and aged out in random order. Each call's result is checked.
//
// Run it with the loop at the top of compile-race-fuzzer.js, but with --useJSThreadInlineJoin=0 and -e "seed = $seed; seconds = 3; kind = '...'".
// `kinds` says which other options each needs. The aging options are --codeBlockAgingLeaseMultiplier=0.0001 --optimizedCodeAgingQuietSeconds=0.001.
//
// The last line counts the programs, and those that got to the case that their kind names.

function makeRandom(start) {
    let state = start * 2654435761 >>> 0 || 1;
    function random(limit) {
        state ^= state << 13;
        state ^= state >>> 17;
        state ^= state << 5;
        return (state >>> 0) % limit;
    }
    return { random, pick: list => list[random(list.length)] };
}
const { random, pick } = makeRandom(seed);
const times = (length, make) => Array.from({ length }, (_, i) => make(i));
const sleep = milliseconds => Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, milliseconds);
const currentTier = $vm.currentTier;
const [baseline, dfg, ftl] = [1, 2, 3];

// f(x, n, o) gives x * n * 4 plus its tier. Each call runs one case, and the compiler is busy with all.
// Its code depends on three variables and on the structure of `o`, which invalidate() and forget() change.
function makeFunction({ cases, loops, inlines }) {
    const term = i => `case ${i}: r += ${inlines ? "same(x)" : "x"} + (((x & 255) * ${i + 1} + a + b + c + o.v) % 7 >> 3); break;`;
    const body = `switch (x % ${cases}) { ${times(cases, term).join(" ")} }`;
    const subject = new Function(`// ${Math.random()}
        let a = 1, b = 1, c = 1;
        const same = x => x;
        return {
            f(x, n, o) { let r = 0; ${loops ? `for (let i = 0; i < n; ++i) ${body}` : `${body} r *= n;`} return r * 4 + currentTier(); },
            invalidate() { a === 1 ? ++a : b === 1 ? ++b : ++c; },
            forget() { this.o = Object.create({ v: 1 }); },
        };`)();
    subject.forget();
    noInline(subject.f);
    return subject;
}

// Returns the tier of the last call.
function call(subject, count, iterations = 1) {
    let result;
    for (let i = 0; i < count; ++i) {
        result = subject.f(i & 63, iterations, subject.o);
        if (result >> 2 !== (i & 63) * iterations)
            throw new Error(`WRONG ${result >> 2} for ${i & 63} * ${iterations}`);
    }
    return result & 3;
}
noInline(call);
noDFG(call);

function heat(subject, tier, limitInSeconds) {
    for (const end = preciseTime() + limitInSeconds; call(subject, 64) < tier;) {
        if (preciseTime() > end)
            return false;
    }
    return true;
}

const zeros = times(2048, () => 0);
const overwriteStack = () => { Math.max.apply(null, zeros); };
noInline(overwriteStack);
noDFG(overwriteStack);

// Calls body(on). on(t, job) runs the job here if t is 0, and otherwise on one of three Threads, and returns once that sleeps again.
function withThreads(body) {
    const workers = times(3, () => {
        const worker = { job: null, outcome: null, bell: new Int32Array(new SharedArrayBuffer(4)) };
        worker.thread = new Thread(() => {
            while (Atomics.wait(worker.bell, 0, 0) && worker.job) {
                let outcome;
                try {
                    const value = worker.job();
                    outcome = () => value;
                } catch (error) {
                    outcome = () => { throw error; };
                }
                Atomics.store(worker, "outcome", outcome);
            }
        });
        return worker;
    });
    function wake(worker, job) {
        worker.job = job;
        worker.outcome = null;
        while (!Atomics.notify(worker.bell, 0)) { }
    }
    try {
        return body((t, job) => {
            if (!t)
                return job();
            const worker = workers[t - 1];
            wake(worker, job);
            while (!Atomics.load(worker, "outcome") || !waiterListSize(worker.bell, 0)) { }
            return worker.outcome();
        });
    } finally {
        workers.forEach(worker => wake(worker, null));
        workers.forEach(worker => worker.thread.join());
    }
}

const kinds = {
    // Whatever has happened to its compilations, a hot function does not wait for a claim to run out, which takes two seconds.
    // Without the aging options. Counts those that were below the FTL after their history.
    claim: () => withThreads(on => {
        const shape = { cases: pick([4, 32, 64]), loops: random(2), inlines: random(2) };
        const subject = makeFunction(shape);
        const history = [];
        const note = (...entry) => history.push(entry.join(" "));
        function warm(t, tier, count, iterations) {
            note("on", t, "to tier", tier, "and", count, "calls of", iterations);
            on(t, () => {
                if (!heat(subject, tier, 0.4)) {
                    // So that a busy machine is not taken for a wait.
                    const isSlowerThanNewOnes = times(4, () => heat(makeFunction(shape), ftl, 60) && !heat(subject, tier, 0.1)).every(Boolean);
                    if (isSlowerThanNewOnes)
                        throw new Error(`WRONG it stays below tier ${tier}\n${JSON.stringify(shape)}\n${history.join("\n")}`);
                }
                call(subject, count, iterations);
            });
        }
        times(4, t => on(t, () => call(subject, 1)));
        let t = random(4);
        for (let i = 1 + random(3); i--;) {
            t = random(3) ? t : random(4);
            warm(t, pick([baseline, dfg, dfg, dfg]), ...pick([[100, 1], [1000, 1], [5000, 1], [2, 20000]]));
            const change = pick(["invalidate", "invalidate", "forget"]);
            const changer = pick([t, random(4)]);
            const callsAgain = random(3);
            const collect = pick([fullGC, fullGC, edenGC]);
            note(change, "on", changer, callsAgain ? "call" : "", collect.name);
            on(changer, () => subject[change]());
            if (callsAgain)
                on(t, () => call(subject, 1));
            on(pick([t, random(4)]), () => collect());
        }
        t = pick([t, random(4)]);
        const wasBelow = on(t, () => call(subject, 1)) < ftl;
        warm(t, ftl, 1, 1);
        return wasBelow;
    }),

    // A function that a Thread has run since the last collection keeps its code, and one that nobody has run loses it.
    // With the aging options and --useConcurrentJIT=0, and without --collectContinuously. Counts those in which code aged out on one thread alone.
    aging() {
        const shapes = times(4, () => ({ cases: pick([1, 4]), loops: random(2), inlines: false }));
        const periods = times(2 + random(3), () => ({
            uses: times(1 + random(8), () => ({ index: random(4), t: random(4), tier: pick([0, 0, baseline, dfg, dfg, ftl]) })),
            isIdle: random(3),
        }));
        const hasCode = subject => $vm.profilesFor(subject.f) !== undefined;
        let hasAgedAlone = false;
        const attempt = milliseconds => withThreads(on => {
            const subjects = shapes.map(makeFunction);
            const tiers = shapes.map(() => []);
            for (const { uses, isIdle } of periods) {
                sleep(milliseconds);
                for (const { index, t, tier } of uses) {
                    const subject = subjects[index];
                    if (!hasCode(subject))
                        tiers[index] = [];
                    hasAgedAlone |= on(t, () => call(subject, 1)) < dfg && tiers[index][t] >= dfg;
                    tiers[index][t] = on(t, () => {
                        while (call(subject, 4) < tier) { }
                        return call(subject, 1);
                    });
                    // A word of parkInWaiterList()'s frame can still point into a CodeBlock of the last job.
                    on(t, overwriteStack);
                }
                (isIdle ? idleFullGC : fullGC)();
                // FTL code of the main thread is old if that has not allocated.
                const lost = uses.find(({ index, t }) => (t || tiers[index][t] < ftl) && !hasCode(subjects[index]));
                if (lost)
                    return `function ${lost.index} has run and lost its code`;
            }
            sleep(milliseconds);
            idleFullGC();
            const kept = subjects.findIndex(hasCode);
            return kept >= 0 && `function ${kept} has not run and kept its code`;
        });
        // The heap's coarse clock may not have moved on yet, and a carrier that is sweeping counts as active.
        for (let milliseconds = 15, failure; (failure = attempt(milliseconds)); milliseconds *= 2) {
            if (milliseconds > 400)
                throw new Error(`WRONG ${failure}\n${JSON.stringify({ shapes, periods })}`);
        }
        return hasAgedAlone;
    },

    // All of it at once, for crashes and hangs. With the aging options. Counts those in which a call ended in the FTL.
    race() {
        const make = ({ random, pick }) => makeFunction({ cases: pick([1, 4, 32]), loops: random(2), inlines: random(2) });
        const subjects = times(pick([1, 3, 10]), () => make({ random, pick }));
        const end = preciseTime() + 0.5 * (globalThis.slow ?? 1);
        function run(start) {
            const { random, pick } = makeRandom(start);
            let highest = 0;
            while (preciseTime() < end) {
                const subject = pick(subjects);
                const use = () => { highest = Math.max(highest, call(subject, ...pick([[1, 1], [100, 1], [3000, 1], [2, 20000]]))); };
                const rest = () => sleep(pick([1, 5, 20]) * (globalThis.slow ?? 1));
                const replace = () => subjects[random(subjects.length)] = make({ random, pick });
                const change = pick([() => subject.invalidate(), () => subject.invalidate(), () => subject.forget(), replace]);
                pick([use, use, use, use, use, () => new Thread(use).join(), rest, rest, change, pick([edenGC, fullGC, idleFullGC])])();
            }
            return highest;
        }
        return times(4, () => new Thread(run, random(1e6))).map(thread => thread.join()).includes(ftl);
    },
};

printErr(`kind ${kind}`);
new Thread(() => { }).join();

let programs = 0;
let hits = 0;
for (const end = preciseTime() + seconds; preciseTime() < end; ++programs)
    hits += kinds[kind]();
print("done", programs, hits);
