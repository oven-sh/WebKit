// Threads get a loop around one read compiled, and another thread then changes what the read depends on.
//
// A group has subjects, which are expressions for x, reads and changes. Each of its reads is raced against each of its changes.
// A change is a list of atomic steps, separated by "; ". It is first run on one thread, with the read behind each step. A racing
// reader may only get those results, in that order, and has to get the last one once it has synchronized.
//
// A read that uses n, the number of reads before it, is a write. `x.count++ - n` is zero unless one has been lost.
// Each race has a realm of its own, in which the group's script runs first. Without a script, or with `isRepeatable`, it is repeated with new subjects.
// The group's `rehearse` runs before each call of the warm-up. A "polymorphic" race is also warmed up on another subject and on a changed one.
//
//   jsc --useJSThreads=1 --useJSThreadsJIT=1 --fireNoThreadsWatchpointAtStart=1 --useDollarVM=1 -e 'requiredTier = 3; hotRaceOptions = { only: /delete/, verbose: true }' jit-properties.js
//
// Another seed gives each pair another subject, way of waiting and placement. The interpreter runs the first pair of each group, and one in ten of the other races.
//
// With the option `places`, the read is stopped behind one instruction while the change is made (for a millisecond at most), at up to
// that many places in turn. Those are in JIT code, or with `inAllCode` also in the operations that it calls. Only on Linux on x86-64.

load("./tiers.js", "caller relative");

var lines = ([text]) => text.split("\n").map(line => line.trim()).filter(Boolean);

var raceHotCode = (() => {
    const { seed = 0, trials = 4, only, verbose = false, secondsToNotice = 60, roles: fixedRoles, places, inAllCode = false, oneIn = requiredTier || only ? 1 : 10 } = globalThis.hotRaceOptions ?? { };
    const [pending, changed, warmingUp] = [0, 1, 2];

    // How the loop learns that the change is complete. Each pair is raced with the first, with one other, and while it is being compiled.
    // The last two park the Thread under its compiled frame.
    const waits = Object.entries({
        "the value": "false",
        "Atomics on a typed array": `Atomics.load(flag, 0) === ${changed}`,
        "Atomics on a property": `Atomics.load(trial, "state") === ${changed}`,
        "a Lock": "trial.lock.hold(trial.isChanged)",
        "Atomics.wait()": `(Atomics.wait(flag, 0, ${pending}), Atomics.load(flag, 0) === ${changed})`,
        "join()": "trial.changeAndJoin()",
    });
    // The first role is the main thread's.
    const placements = [["read", "change"], ["change", "read"], ["idle", "read", "change"], ["read", "read", "change"], ["change", "read", "read"]];

    let scripts = 0;
    function compile({ script, rehearse = "", subject, otherSubject, read, change, isDone, isConstant })
    {
        const realm = createGlobalObject();
        // The number keeps the code cache from handing out the profiles of an earlier race.
        return realm.loadString(`${script ?? ""};
            const currentTier = $vm.currentTier;
            const makeSubject = () => (${subject});
            ${isConstant ? "const x = makeSubject();" : ""}
            function hot(${isConstant ? "unused" : "x"}, trial, reader, stride)
            {
                const flag = trial.flag, previous = reader.value;
                let n = reader.reads, isDone = false, value = (${read});
                const end = ++n + trial.turns;
                trial.willLoop(reader);
                for (; value === previous && !isDone && n < end; n += stride) {
                    isDone = ${isDone};
                    value = (${read});
                }
                reader.reads = n;
                reader.isDone = isDone;
                reader.tier = currentTier();
                return value;
            }
            const meet = $vm.meetBetweenInstructions;
            function stepped(${isConstant ? "unused" : "x"}, n, words, reader)
            {
                meet(words, ${inAllCode});
                const value = (${read});
                meet();
                reader.tier = currentTier();
                return value;
            }
            noInline(hot);
            noInline(stepped);
            ({
                hot,
                stepped,
                make: ${isConstant ? "() => x" : "makeSubject"},
                makeOther: () => (${otherSubject}),
                rehearse(x) { ${rehearse}; },
                read: (x, n) => (${read}),
                steps: [${change.split(/; (?!})/).map(step => `x => { ${step}; }`)}],
            }) // ${++scripts}`);
    }

    function outcomeOf(func)
    {
        try {
            return func();
        } catch (error) {
            return error.name;
        }
    }

    function resultsOnOneThread(race)
    {
        const { make, read, steps } = compile(race);
        const x = make();
        return [() => { }, ...steps].map((step, n) => {
            step(x);
            return outcomeOf(() => read(x, n));
        });
    }

    class Trial {
        flag = new Int32Array(new SharedArrayBuffer(4));
        lock = new Lock;
        loops = 0;
        hasBegun = false;
        isChanged = () => this.stateUnderLock === changed;

        constructor(state, turns, change)
        {
            this.flag[0] = this.state = this.stateUnderLock = state;
            this.turns = turns;
            this.change = change;
        }

        willLoop(reader)
        {
            if (reader.trial === this)
                return;
            reader.trial = this;
            Atomics.add(this, "loops", 1);
            Atomics.notify(this, "loops");
        }

        changeAndPublish()
        {
            Atomics.store(this, "hasBegun", true);
            this.change();
            Atomics.store(this, "state", changed);
            Atomics.store(this.flag, 0, changed);
            Atomics.notify(this.flag, 0);
            this.lock.hold(() => this.stateUnderLock = changed);
        }

        changeAndJoin()
        {
            if (this.state === pending)
                new Thread(() => this.changeAndPublish()).join();
            return this.state === changed;
        }
    }
    // Inlined, they would exit on the branches that the warm-up does not take.
    noInline(Trial.prototype.willLoop);
    noInline(Trial.prototype.changeAndJoin);

    // Returns whether a change began while a loop was running.
    function run(race, fail)
    {
        const results = resultsOnOneThread(race);
        const last = results.at(-1);
        const { hot, make, makeOther, rehearse, read, steps } = compile(race);
        const readers = race.roles.filter(role => role === "read").length;
        const shared = { x: undefined, trial: undefined, made: 0, finished: 0, didOverlap: false };

        // Nothing could stop the other threads.
        function abort(message)
        {
            printErr(`${message}: ${race.description}`);
            $vm.abort();
        }

        function advance(object, key)
        {
            Atomics.add(object, key, 1);
            Atomics.notify(object, key);
        }

        function waitFor(object, key, count, seconds = Infinity)
        {
            for (let value; (value = Atomics.load(object, key)) < count;) {
                if (Atomics.wait(object, key, value, seconds * 1000) === "timed-out")
                    abort("the loop never saw the change");
            }
        }

        function readDuring(trial, x, needsTier)
        {
            const reader = { value: results[0], reads: 0, isDone: false, tier: 0, trial: undefined };
            const seen = [reader.value];
            let position = 0;
            function observe(value, isSynchronized)
            {
                if (value !== reader.value && seen.length < 10)
                    seen.push(value);
                reader.value = value;
                position = position < 0 ? position : results.indexOf(value, isSynchronized ? results.length - 1 : position);
            }
            function loop(trial, stride)
            {
                reader.isDone = false;
                observe(outcomeOf(() => hot(x, trial, reader, stride)), reader.isDone);
                return reader.tier;
            }

            const rehearsal = new Trial(warmingUp, 20, trial.change);
            const others = race.isPolymorphic ? [make(), makeOther()] : [];
            if (others.length)
                steps.forEach(step => step(others[0]));
            function warm()
            {
                others.forEach(other => outcomeOf(() => hot(other, rehearsal, { ...reader, value: read(other, 0) }, 1)));
                rehearse(x);
                return loop(rehearsal, 1);
            }

            if (race.isEarly) {
                trial.willLoop(reader);
                for (let i = 0; i < 20000 && Atomics.load(trial, "state") === pending; ++i)
                    loop(rehearsal, 1);
            } else if (needsTier) {
                const tier = warmUp(warm);
                if (tier < requiredTier)
                    fail(`stayed in the ${tierNames[tier]}`);
            } else
                for (let i = 0; i < 30 && warm() < requiredTier; ++i) { }

            if (race.wait === "the value" && reader.value !== last) {
                while (position >= 0 && reader.value !== last)
                    loop(trial, 0);
            } else {
                for (let i = 0; i < 500 && Atomics.load(trial, "state") === pending; ++i)
                    loop(trial, 1);
            }

            if (Atomics.load(trial, "hasBegun"))
                shared.didOverlap = true;
            trial.willLoop(reader);
            if (race.wait === "join()")
                trial.changeAndJoin();
            Atomics.wait(trial.flag, 0, pending);
            // Code that was compiled from the old state may be installed only now.
            const deadline = preciseTime() + 0.01;
            do
                observe(outcomeOf(() => hot(x, rehearsal, reader, 1)), true);
            while (race.isEarly && reader.tier < requiredTier && preciseTime() < deadline);
            observe(outcomeOf(() => read(x, reader.reads)), true);
            if (position < 0)
                fail(`got ${seen.map(String).join(", ")}, or got it late, where one thread gets ${results.map(String).join(", ")}`);
        }

        function play(role, index)
        {
            for (let i = 0; role !== "idle" && i < (race.isRepeatable && !race.isEarly ? trials : 1); ++i) {
                if (index === race.roles.indexOf(race.maker)) {
                    const x = shared.x = make();
                    shared.trial = new Trial(pending, 2000, () => steps.forEach(step => step(x)));
                    advance(shared, "made");
                }
                waitFor(shared, "made", i + 1);
                const { x, trial } = shared;
                // Each time that the code is thrown away, it takes twice as long to come back.
                if (role === "read")
                    readDuring(trial, x, i < 4);
                else {
                    waitFor(trial, "loops", readers);
                    if (race.isEarly || race.wait === "Atomics.wait()")
                        Atomics.wait(trial, "loops", readers, race.isEarly ? race.delay : 0.2);
                    if (race.wait !== "join()")
                        trial.changeAndPublish();
                }
                advance(shared, "finished");
                waitFor(shared, "finished", (i + 1) * (readers + 1), role === "change" ? secondsToNotice : Infinity);
            }
        }

        function playOrAbort(role, index)
        {
            try {
                play(role, index);
            } catch (error) {
                abort(`threw ${error}`);
            }
        }

        const threads = race.roles.slice(1).map((role, index) => new Thread(playOrAbort, role, index + 1));
        playOrAbort(race.roles[0], 0);
        threads.forEach(thread => thread.join());
        return shared.didOverlap;
    }

    function runAtEachPlace(race, fail)
    {
        const results = resultsOnOneThread(race);
        const words = new Int32Array(new SharedArrayBuffer(8));
        const [countdown, request] = [0, 1];
        const [requested, over, begun] = [1, 2, 3];
        let code, job, meetings = 0;

        const changer = new Thread(() => {
            for (let state, spins = 0; (state = Atomics.load(words, request)) !== over;) {
                if (!state) {
                    // Nothing notifies it of a meeting.
                    if (!(++spins & 1023))
                        Atomics.wait(words, request, 0, 0.01);
                    continue;
                }
                Atomics.store(words, request, begun);
                try {
                    job();
                } catch (error) {
                    fail(`threw ${error}`);
                }
                Atomics.store(words, request, 0);
                Atomics.notify(words, request);
            }
        });
        function waitForChanger()
        {
            for (let state; state = Atomics.load(words, request);)
                Atomics.wait(words, request, state);
        }
        function onChanger(func)
        {
            job = func;
            Atomics.store(words, request, requested);
            waitForChanger();
        }

        // Returns how many instructions it has counted.
        function meetAt(place)
        {
            // Before the exits add up to another compilation.
            const isNew = !(meetings++ % 20) || !race.isRepeatable;
            const { stepped, make, makeOther, rehearse, read, steps } = code = isNew ? compile(race) : code;
            const change = x => steps.forEach(step => step(x));
            let x, reads = 0;
            if (race.maker === "change")
                onChanger(() => x = make());
            else
                x = make();

            // The first change of a kind fires watchpoints, which would hide the rest.
            const others = isNew && race.isRepeatable ? [make(), makeOther()] : [];
            if (others.length)
                onChanger(() => change(others[0]));
            const reader = { tier: 0 };
            function warm()
            {
                if (race.isPolymorphic)
                    others.forEach(other => outcomeOf(() => stepped(other, 0, undefined, reader)));
                const subject = race.isRepeatable ? make() : x;
                rehearse(subject);
                stepped(subject, race.isRepeatable ? 0 : reads++, undefined, reader);
                return reader.tier;
            }
            const tier = warmUp(warm);
            if (tier < requiredTier) {
                fail(`stayed in the ${tierNames[tier]}`);
                return 0;
            }
            // Fills the inline caches.
            for (let i = 0; isNew && i < 5; ++i)
                warm();

            job = () => change(x);
            Atomics.store(words, countdown, place);
            const during = outcomeOf(() => stepped(x, reads++, words, reader));
            $vm.meetBetweenInstructions();
            const left = Atomics.load(words, countdown);
            if (left)
                onChanger(job);
            waitForChanger();
            const after = [outcomeOf(() => stepped(x, reads++, undefined, reader)), outcomeOf(() => read(x, reads))];
            if (!results.includes(during) || after.some(value => value !== results.at(-1)))
                fail(`got ${[during, ...after].map(String).join(", ")} at place ${place}, where one thread gets ${results.map(String).join(", ")}`);
            return place - left;
        }

        try {
            // A system call cuts the count short.
            const count = Math.max(meetAt(5000), meetAt(5000));
            if (!count)
                fail("no instruction was stepped");
            const stride = Math.ceil(count / places);
            for (let place = 1 + seed % stride; place <= count && meetAt(place); place += stride) { }
        } finally {
            Atomics.store(words, request, over);
            changer.join();
        }
    }

    return function raceHotCode(groups)
    {
        const failures = [];
        const variants = places ? [0] : requiredTier ? [0, 1, 2] : [0, 1];
        for (const [name, { script, isRepeatable = script === undefined, rehearse, subjects = ["undefined"], reads, changes }] of Object.entries(groups)) {
            for (const [read, change, variant] of reads.flatMap(read => changes.flatMap(change => variants.map(variant => [read, change, variant])))) {
                // By its text, so that a new line changes no other race.
                let state = [...read + change + variant].reduce((hash, character) => Math.imul(hash, 31) + character.charCodeAt(0), seed);
                const pick = list => list[((state = Math.imul(state ^ state >>> 15, 0x2c1b3c6d) + 0x9e3779b9) >>> 8) % list.length];

                const [wait, isDone] = variant === 1 ? pick(waits.slice(1)) : waits[0];
                const roles = fixedRoles ?? pick(/\bn\b/.test(read) || wait === "join()" ? placements.slice(0, 3) : placements);
                const race = {
                    script, rehearse, read, change, wait, isDone, roles,
                    subject: pick(subjects),
                    otherSubject: pick(subjects),
                    maker: pick(["read", "change"]),
                    isConstant: pick([false, false, true]) && !(places && isRepeatable),
                    isEarly: variant === 2,
                    delay: pick([0.1, 0.2, 0.4, 0.7, 1]) * requiredTier ** 2 / 2,
                };
                race.isRepeatable = isRepeatable && !race.isConstant;
                race.isPolymorphic = race.isRepeatable && !rehearse && !race.isEarly && pick([false, true]);
                race.description = `${name} | ${race.isConstant ? "const " : ""}x = ${race.subject} | ${read} | ${change} | ${places ? "stepped" : race.isEarly ? "early" : `waits for ${wait}`}${race.isPolymorphic ? ", polymorphic" : ""} | ${places ? placements[0] : roles}`;
                const isInSample = (read === reads[0] && change === changes[0]) || !pick([...Array(oneIn).keys()]);
                if (!isInSample || (only && !only.test(race.description)))
                    continue;
                if (verbose)
                    printErr(race.description);
                let failure;
                const fail = message => failure ??= message;
                if (places)
                    runAtEachPlace(race, fail);
                else
                    for (let attempts = 1; !run(race, fail) && attempts < 5; ++attempts) { }
                if (failure)
                    failures.push(`${failure}: ${race.description}`);
            }
        }
        if (failures.length)
            throw new Error(`${failures.length} races failed with seed ${seed}:\n${failures.join("\n")}`);
    };
})();
