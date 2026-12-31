// Threads make new code hot and go to sleep in random ways while it is compiled, for about as long as it takes until code is installed
// for them or the monitor dozes. Meanwhile another changes what the code relies on, or collects.
// The code must see each change, and no Thread may wake late, start late or get a deadlock error.
//
// Run it with the loop at the top of compile-race-fuzzer.js and -e "seed = $seed; seconds = 3". `patience` is the delay that fails, in ms.
//
// The last line counts the functions, and those that ran as optimized code for the first time right after a sleep.

const patience = globalThis.patience ?? 1000, end = preciseTime() + seconds;
globalThis.kind ??= ["quiet", "collecting", "starting", "spinning"][seed % 4];
print(`kind ${kind}`);

function makeRandom(salt) {
    let state = (seed + salt * 1000003) * 2654435761 >>> 0 || 1;
    return limit => {
        state ^= state << 13;
        state ^= state >>> 17;
        state ^= state << 5;
        return (state >>> 0) % limit;
    };
}
const duration = random => [0, 1, 4, 5, 7, 10, 12, 20, 49, 99][random(10)] + random(2000) / 1000;
function timed(name, expected, func) {
    const start = preciseTime();
    func();
    const delay = (preciseTime() - start) * 1000 - expected;
    if (delay > patience)
        throw new Error(`${name} was late by ${Math.round(delay)} ms`);
}
const nap = ms => timed("A timed wait", ms, () => Atomics.wait({ word: 0 }, "word", 0, ms));

const changes = [
    (world, value) => world.proto.x = value,
    (world, value) => world.o.x = value,
    (world, value) => Object.defineProperty(world.proto, "x", { get: () => value }),
    (world, value) => Object.setPrototypeOf(world.o, { x: value, m: world.proto.m }),
    (world, value) => world.proto.m = () => value,
    (world, value) => world.setVariable(value - 1),
];
function makeWorld(random) {
    return new Function(`// ${random(1e9)}
        let variable = 0;
        const proto = { x: 1, m() { return this.x + variable; } }, o = Object.create(proto);
        const world = { proto, o, setVariable(value) { variable = value; } };
        world.read = (turns, pause) => {
            const isOptimized = $vm.dfgTrue();
            let value = 0;
            for (let i = 0; i < turns; ++i) {
                ${"value = (value + o.m()) | 0;".repeat(1 + random(40))}
                value = o.m();
            }
            pause();
            return o.m() * 2 + isOptimized;
        };
        noInline(world.read);
        return world;`)();
}

function work(index) {
    const random = makeRandom(index), mail = { turn: 0, job: null }, lock = new Lock, nothing = () => { };
    const pass = turn => (Atomics.store(mail, "turn", turn), Atomics.notify(mail, "turn"));
    const waitWhile = (turn, ms) => { while (Atomics.load(mail, "turn") === turn) Atomics.wait(mail, "turn", turn, ms); };
    const partner = new Thread(() => {
        for (waitWhile(0); mail.job; waitWhile(0))
            mail.job();
    });
    const ask = job => (mail.job = job, pass(1));
    const sleeps = {
        notified: job => (ask(() => (job(), pass(0))), waitWhile(1)),
        notifiedBeforeTimeout: job => (ask(() => (job(), pass(0))), waitWhile(1, 30000)),
        polling: job => (ask(() => (job(), Atomics.store(mail, "turn", 0))), waitWhile(1, 1 + duration(random) / 4)),
        locked: job => (ask(() => lock.hold(() => (pass(0), job()))), waitWhile(1), lock.hold(nothing)),
        alone: job => job(),
        ...kind === "starting" && { joining: job => new Thread(job).join(), started: job => (new Thread(() => (job(), Atomics.store(job, "done", 1), Atomics.notify(job, "done"))), Atomics.wait(job, "done", 0)) },
    };
    const names = Object.keys(sleeps), counts = [0, 0];
    try {
        while (preciseTime() < end) {
            const world = makeWorld(random), before = duration(random), after = random(2) && duration(random), change = random(2) && changes[random(changes.length)];
            const collect = kind === "collecting" && [edenGC, fullGC, nothing][random(3)], name = names[random(names.length)];
            const job = () => {
                nap(before);
                change && change(world, 7);
                collect && collect();
                nap(after);
            };
            job.done = 0;
            const sleep = () => timed(`A sleep (${name})`, before + after, () => sleeps[name](job));
            let last = 0;
            for (let bursts = 1 + random(3); bursts--; bursts && nap(1 + random(8))) {
                for (let calls = 2 << random(8); calls--;)
                    last = world.read(5, nothing);
            }
            const results = [random(3) ? (sleep(), world.read(1, nothing)) : world.read(1 << random(11), sleep)];
            for (let i = 0; i < 20; ++i)
                results.push(world.read(5, nothing));
            if (results.some(result => result >> 1 !== (change ? 7 : 1)))
                throw new Error(`Stale results after ${name} and ${change}: ${results.map(result => result >> 1)}`);
            ++counts[0];
            counts[1] += results[0] & ~last & 1;
        }
    } finally {
        ask(null);
        partner.join();
    }
    return counts;
}

const random = makeRandom(100);
const spinner = kind === "spinning" && new Thread(() => { while (preciseTime() < end) { } });
const threads = Array.from({ length: [0, 1, 1, 2, 4, 12][random(6)] }, (_, i) => new Thread(() => work(i + 1)));
const all = [!threads.length || random(2) ? work(0) : [0, 0], ...threads.map(thread => thread.join())];
spinner && spinner.join();
print(`done ${[0, 1].map(i => all.reduce((sum, counts) => sum + counts[i], 0)).join(" ")}`);
